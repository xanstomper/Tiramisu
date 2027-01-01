// tests/test_telemetry_fixes.cpp
// Focused gate verifying telemetry-driven crash fixes across PE32/PE64 titles:
//   - kernel32/kernelbase handle validation, threadpool I/O, AppPolicy, named mutex resets
//   - _open_osfhandle safety on synthetic handles
//   - PE32 x87 _CI*, SSE2 _libm_sse2_*, _setjmp3/longjmp, RaiseException SEH,
//     MSVCP140/VCRUNTIME140 mangled ABI + stream/mutex/RTTI, Shlwapi StrFormatKBSize, libcef
//   - Missing exports across mss32, d3dx9_41/42, gdiplus, uxtheme, bthprops, tbs,
//     comctl32, advapi32, user32 DDE/UI, dsound ordinals, winmm, imm32, mfplay, xaudio2_9

#include "../src/trt/trt.h"
#include "../src/trt/apiset.h"
#include "../src/trt/bridge_msvcrt.h"
#include "../src/trt/cxx_eh.h"
#include "../src/trt/bridge_audio.h"
#include "../src/trt/bridge_avifil32.h"
#include "../src/trt/bridge_miles.h"
#include "../src/trt/bridge_opengl32.h"
#include "../src/trt/pe.h"
#include "../src/trt/pe_exports.h"
#include "../src/trt/thunk.h"
#include "../src/trt/x86_cpu.h"
#include "../src/trt/bridge_reg.h"
#include "../src/trt/bridge_crypt32.h"
#include "../src/trt/bridge_msi.h"
#include "../src/trt/bridge_wininet.h"
#include "../src/trt/bridge_winhttp.h"
#include "../src/trt/bridge_iphlpapi.h"
#include "../src/trt/bridge_ws2.h"
#include "../src/trt/net_http.h"
#include "../src/trt/bridge_d3d9.h"
#include "../src/trt/engine_synthesizer.h"
#include "../src/trt/images.h"
#include "../src/trt/input.h"
#include "../src/trt/bridge_psapi.h"
#include "../src/trt/bridge_dbghelp.h"

#include <atomic>
#include <memory>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <mutex>
#include <setjmp.h>
#include <string>
#include <limits>
#include <sys/mman.h>
#include <sys/statvfs.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern "C" {
int trt_abi_arg_count(const char* module, const char* symbol);
int x86_is_cdecl(const char* module, const char* symbol);
uint32_t x86_dispatch_import(x86_context* ctx, int trap_index,
                             const char* module, const char* symbol,
                             int* out_nargs, int* out_cdecl);
i32 TRT_GUEST_ABI trt_ucrt_open_osfhandle(i64 osf, i32 flags);
u32 trt_pe32_bind_dynamic(const char* module, const char* symbol, u32 ordinal,
                          void* host_fn);
extern char trt_pe32_missing_import_marker;
void* trt_pe32_trap_host_fn(int index);
void trt_sync_reset_launch_stats(void);
u32 TRT_STDCALL trt_GetLastError(void);
void TRT_STDCALL trt_SetLastError(u32 error);
int trt_bridge_register_nvapi(void);
int trt_bridge_register_msvcp80(void);
int trt_bridge_register_hid(void);
int trt_bridge_register_sys_extras(void);
int trt_bridge_register_winrt(void);
void trt_msvcp140_cnd_thread_exit(void);
u32 TRT_STDCALL trt_GetCurrentThreadId(void);
u64 trt_telemetry_exit_caller(void);
}
extern void (*trt_boot_exit_trap)(int code);

static size_t g_pass = 0;
static size_t g_fail = 0;

static void check(bool ok, const char* name) {
  if (ok) {
    ++g_pass;
  } else {
    ++g_fail;
    fprintf(stderr, "FAIL: %s\n", name);
  }
}

// Capture the arguments *after* normal PE32 trap dispatch. No GPU required.
static u64 observed_vk_args[3];
static double observed_translation[3];
static i32 TRT_GUEST_ABI capture_bind_buffer(void*, u64 buffer, u64 memory, u64 offset) {
  observed_vk_args[0] = buffer;
  observed_vk_args[1] = memory;
  observed_vk_args[2] = offset;
  return 41;
}
static void TRT_GUEST_ABI capture_translation(double x, double y, double z) {
  observed_translation[0] = x;
  observed_translation[1] = y;
  observed_translation[2] = z;
}
static float tex4[4];
static double vertex4[4];
static void TRT_GUEST_ABI capture_tex(float x, float y, float z, float w) {
  tex4[0]=x; tex4[1]=y; tex4[2]=z; tex4[3]=w;
}
static void TRT_GUEST_ABI capture_vertex(double x, double y, double z, double w) {
  vertex4[0]=x; vertex4[1]=y; vertex4[2]=z; vertex4[3]=w;
}
#include "legacy_dispatch.inc"
static void test_pe32_graphics_wide_arguments() {
  x86_context ctx{};
  x86_cpu_init(&ctx);
  if (x86_mem_commit(&ctx, 0x10000, 0x10000) != 0) {
    check(false, "PE32 graphics test stack"); x86_cpu_reset(&ctx); return;
  }
  ctx.regs.esp = 0x1f000;
  auto dispatch = [&](const char* module, const char* symbol, void* target,
                      const u32* words, int count, u32 expected_result) {
    for (int i=0; i<count; ++i)
      x86_mem_write32(&ctx, ctx.regs.esp + 4 + i*4, words[i]);
    u32 va=trt_pe32_bind_dynamic(module, symbol, 0, target);
    if (!trt_pe32_is_trap(va)) { check(false, "graphics probe bound to trap"); return; }
    int arity=-1, caller=-1;
    u32 result=x86_dispatch_import(&ctx, (va-TRT_PE32_TRAP_BASE)/4, module, symbol, &arity, &caller);
    check(arity==count && !caller, "graphics trap reports exact DWORD stack cleanup");
    check(result==expected_result, "graphics trap completes the registered operation");
  };
  {
    const i32 bounds[4]={4,8,22,18};
    memcpy(ctx.mem.base+0x11000,bounds,sizeof(bounds));
    const u32 pt[]={0x11000,9,14};
    dispatch("user32","PtInRect",trt_resolve_module(nullptr,"user32.dll","PtInRect",0),pt,3,1);
    const u32 val[]={0x12000,3,5,8,7};
    x86_mem_write32(&ctx,0x12000,8);
    x86_mem_write32(&ctx,0x12004,7);
    dispatch("kernelbase","InterlockedCompareExchange64",
             trt_resolve_module(nullptr,"kernel32.dll","InterlockedCompareExchange64",0),val,5,8);
    check(ctx.regs.edx==7 && x86_mem_read32(&ctx,0x12000)==3 && x86_mem_read32(&ctx,0x12004)==5,
          "PE32 compare-exchange preserves both 64-bit operands and EDX:EAX");
    const u32 ring[]={1,0,0,2,2,0x12000};
    dispatch("kernel32","CreateIoRing",trt_resolve_module(nullptr,"kernel32.dll","CreateIoRing",0),
             ring,6,0x80004001u);
    check(!x86_mem_read32(&ctx,0x12000) && x86_mem_read32(&ctx,0x12004)==5,
          "I/O ring unsupported result clears only the guest handle");
  }
  const u32 words[]{0,0x11223344,0x55667788,0xaabbccdd,0x12345678,0x98765432,0xfedcba98};
  dispatch("vulkan-1", "vkBindBufferMemory", (void*)capture_bind_buffer, words,7,41);
  check(observed_vk_args[0]==0x5566778811223344ULL &&
        observed_vk_args[1]==0x12345678aabbccddULL &&
        observed_vk_args[2]==0xfedcba9898765432ULL, "Vulkan receives two complete handles and offset");
  double values[]{-0.25, 1.125, 16385.5}; u32 doubles[6]{};
  memcpy(doubles, values, sizeof(values));
  dispatch("opengl32", "glTranslated", (void*)capture_translation,doubles,6,0);
  check(!memcmp(observed_translation,values,sizeof(values)), "GL doubles reach the host floating-point ABI");
  double vertex[]{-22.0, 1.125, 3.5, 0.25};
  float tex[]{0.125f,-1.25f,8.5f,2.f};
  u32 vd[8], tf[4];
  memcpy(vd,vertex,sizeof(vd));
  memcpy(tf,tex,sizeof(tf));
  dispatch("opengl32","glVertex4d",(void*)capture_vertex,vd,8,0);
  check(!memcmp(vertex4,vertex,sizeof(vd)), "PE32 vertex passes all four doubles");
  dispatch("opengl32","glTexCoord4f",(void*)capture_tex,tf,4,0);
  check(!memcmp(tex4,tex,sizeof(tf)), "PE32 texture coordinates arrive in float registers");
  dispatch("opengl32","glTexCoord3d",(void*)capture_translation,vd,6,0);
  check(!memcmp(observed_translation,vertex,sizeof(observed_translation)), "PE32 texture doubles use six words");
  x86_cpu_reset(&ctx);
}

// x86 variadic bridges (wsprintf/printf family): the arity table lists
// only named args, so variadic arguments used to never reach the 64-bit
// bridge and the first %s dereferenced garbage host-side (CurseForge /
// SteamSetup wsprintfW, Half-Life wsprintfA host faults). These run
// through x86_dispatch_import with arguments on the guest stack, the
// exact trap path that was broken; direct bridge calls always passed.
static void test_pe32_variadic_bridge() {
  x86_context ctx{};
  x86_cpu_init(&ctx);
  if (x86_mem_commit(&ctx, 0x10000, 0x10000) != 0) {
    check(false, "PE32 variadic test memory");
    x86_cpu_reset(&ctx);
    return;
  }
  const u32 stack = 0x1f000, out = 0x11000, fmt = 0x12000;
  const u32 str = 0x13000, wstr = 0x13800, arglist = 0x14000;
  ctx.regs.esp = stack;
  int nargs = -1, is_cdecl = -1;
  auto put_a = [&](u32 va, const char* text) {
    memcpy(ctx.mem.base + va, text, strlen(text) + 1);
  };
  auto put_w = [&](u32 va, const char* text) {
    for (int i = 0;; ++i) {
      x86_mem_write16(&ctx, va + 2 * i, (u16)(u8)text[i]);
      if (!text[i]) break;
    }
  };
  auto call = [&](const char* module, const char* symbol,
                  std::initializer_list<u32> words) {
    int i = 0;
    for (u32 w : words) x86_mem_write32(&ctx, stack + 4 + 4 * i++, w);
    memset(ctx.mem.base + out, 0, 256);
    return x86_dispatch_import(&ctx, -1, module, symbol, &nargs, &is_cdecl);
  };
  auto out_is_a = [&](const char* expect) {
    return strcmp((const char*)ctx.mem.base + out, expect) == 0;
  };
  auto out_is_w = [&](const char* expect) {
    for (int i = 0;; ++i) {
      if (x86_mem_read16(&ctx, out + 2 * i) != (u16)(u8)expect[i])
        return false;
      if (!expect[i]) return true;
    }
  };
  put_a(str, "hi");
  put_w(wstr, "hi");

  // The queued host fault itself: wsprintfW with %s past the named args.
  put_w(fmt, "%s %d %x");
  u32 rc = call("user32", "wsprintfW", {out, fmt, wstr, 42, 0xAB});
  check(rc == 8 && out_is_w("hi 42 ab") && nargs == 2 && is_cdecl,
        "PE32 wsprintfW receives variadic %s/%d/%x through dispatch");
  // %S is the narrow string in wsprintfW; %% consumes nothing; %*d
  // consumes the width argument before the value.
  put_a(str, "yo");
  put_w(fmt, "%S %% %*d");
  rc = call("user32", "wsprintfW", {out, fmt, str, 5, 7});
  check(out_is_w("yo %     7"),
        "PE32 wsprintfW %S, %%%% and %*d argument counting");
  // wsprintfW's formatter consumes a slot even for an unknown spec.
  put_w(fmt, "%q %d");
  rc = call("user32", "wsprintfW", {out, fmt, 111, 42});
  check(out_is_w("%q 42"),
        "PE32 wsprintfW unknown specifier still consumes its slot");
  // wvsprintfW: arglist is a guest pointer to 4-byte guest slots.
  put_w(fmt, "%s %d");
  x86_mem_write32(&ctx, arglist, wstr);
  x86_mem_write32(&ctx, arglist + 4, 123);
  rc = call("user32", "wvsprintfW", {out, fmt, arglist});
  check(rc == 6 && out_is_w("hi 123"),
        "PE32 wvsprintfW expands the guest arglist");

  put_a(str, "ab");
  put_a(fmt, "%s %lld %c");
  rc = call("user32", "wsprintfA",
            {out, fmt, str, 0xFFFFFFFEu, 0xFFFFFFFFu, 'Z'});
  check(out_is_a("ab -2 Z"),
        "PE32 wsprintfA rejoins a 64-bit variadic argument");
  // CRT core prints an unknown specifier literally, consuming nothing.
  put_a(fmt, "%q %d");
  rc = call("msvcrt", "sprintf", {out, fmt, 42});
  check(out_is_a("q 42"),
        "PE32 sprintf unknown specifier consumes no argument");
  // Double variadic: two guest slots become one host slot, and the
  // argument after it must still land in order.
  put_a(str, "pi");
  put_a(fmt, "%s %.2f %u");
  double pi = 3.14159;
  u64 pi_bits;
  memcpy(&pi_bits, &pi, sizeof(pi_bits));
  rc = call("msvcrt", "sprintf",
            {out, fmt, str, (u32)pi_bits, (u32)(pi_bits >> 32), 7});
  check(out_is_a("pi 3.14 7"),
        "PE32 sprintf double variadic plus trailing argument");
  put_a(fmt, "%s-%d");
  put_a(str, "abcdef");
  rc = call("msvcrt", "snprintf", {out, 6, fmt, str, 9});
  check(out_is_a("abcde") && rc > 5,
        "PE32 snprintf variadic with truncation");
  put_a(str, "hi");
  put_a(fmt, "%s %d");
  rc = call("msvcrt", "_snprintf", {out, 64, fmt, str, 8});
  check(out_is_a("hi 8"), "PE32 _snprintf variadic through dispatch");
  // vsprintf guest arglist expansion.
  put_a(fmt, "%s %x");
  x86_mem_write32(&ctx, arglist, str);
  x86_mem_write32(&ctx, arglist + 4, 0xFF);
  rc = call("msvcrt", "vsprintf", {out, fmt, arglist});
  check(out_is_a("hi ff"), "PE32 vsprintf expands the guest arglist");
  // printf: format is argument 0, variadic tail follows it.
  put_a(fmt, "n=%d %s\n");
  rc = call("msvcrt", "printf", {fmt, 5, str});
  check(rc == 7 && nargs == 1 && is_cdecl,
        "PE32 printf receives variadic arguments");
  put_w(fmt, "w=%d %s\n");
  rc = call("msvcrt", "wprintf", {fmt, 6, wstr});
  check(rc == 7 && nargs == 1 && is_cdecl,
        "PE32 wprintf receives variadic arguments");
  // %p prints the guest VA the caller passed, not a host address.
  put_a(fmt, "%p");
  rc = call("msvcrt", "sprintf", {out, fmt, 0x1234ABCDu});
  check(strstr((const char*)ctx.mem.base + out, "1234abcd") != nullptr,
        "PE32 sprintf %p prints the raw guest address");
  // Wide CRT: swprintf named args are (out, count, fmt).
  put_w(fmt, "%s %d");
  rc = call("msvcrt", "swprintf", {out, 64, fmt, wstr, 3});
  check(out_is_w("hi 3") && nargs == 3 && is_cdecl,
        "PE32 swprintf receives variadic arguments");
  x86_cpu_reset(&ctx);
}

// WideCharToMultiByte's def (arg 6) and used (arg 7) are guest pointers.
// The x86 pointer mask shared MultiByteToWideChar's 0x14 (src+dst only),
// so a guest passing either handed the host a raw 32-bit VA and
// codepage.cpp host-AVed dereferencing def[0] / writing *used
// (host_fault tiramisu.exe+0x3b1022: Umineko, LISA, Undertale,
// deltarune-yellow, Batman Arkham Origins). Through the trap dispatch,
// like the variadic tests above: direct bridge calls always passed.
static void test_pe32_widechar_def_used() {
  x86_context ctx{};
  x86_cpu_init(&ctx);
  if (x86_mem_commit(&ctx, 0x10000, 0x10000) != 0) {
    check(false, "PE32 WideCharToMultiByte test memory");
    x86_cpu_reset(&ctx);
    return;
  }
  const u32 stack = 0x1f000, src = 0x11000, dst = 0x12000;
  const u32 def = 0x13000, used = 0x14000;
  ctx.regs.esp = stack;
  int nargs = -1, is_cdecl = -1;
  // "A" + U+4E2D: unrepresentable in CP1252, so def is substituted and
  // *used must be set -- both guest pointers get dereferenced host-side.
  x86_mem_write16(&ctx, src, 'A');
  x86_mem_write16(&ctx, src + 2, 0x4E2D);
  x86_mem_write16(&ctx, src + 4, 0);
  memcpy(ctx.mem.base + def, "#", 2);
  x86_mem_write32(&ctx, used, 0x7FFFFFFFu);
  const u32 words[] = {1252, 0, src, 0xFFFFFFFFu, dst, 64, def, used};
  for (int i = 0; i < 8; ++i)
    x86_mem_write32(&ctx, stack + 4 + 4 * i, words[i]);
  memset(ctx.mem.base + dst, 0, 64);
  const u32 rc = x86_dispatch_import(&ctx, -1, "kernel32",
                                     "WideCharToMultiByte", &nargs,
                                     &is_cdecl);
  check(rc == 3 && nargs == 8 &&
            strcmp((const char*)ctx.mem.base + dst, "A#") == 0 &&
            x86_mem_read32(&ctx, used) == 1,
        "PE32 WideCharToMultiByte def/used guest pointers translated");
  x86_cpu_reset(&ctx);
}

static void test_pe32_wgl_proc_address() {
  x86_context ctx{};
  x86_cpu_init(&ctx);
  constexpr u32 stack = 0x1f000, name = 0x11000, high_name = 0x80010ff8;
  if (x86_mem_commit(&ctx, 0x10000, 0x10000) != 0 ||
      x86_mem_commit(&ctx, 0x80010000, 0x2000) != 0) {
    check(false, "PE32 WGL lookup fixture maps guest name and stack pages");
    x86_cpu_reset(&ctx);
    return;
  }
  ctx.regs.esp = stack;
  int nargs = -1, cdecl = -1;
  const auto lookup = [&](u32 address) {
    x86_mem_write32(&ctx, stack + 4, address);
    return x86_dispatch_import(&ctx, -1, "opengl32.dll", "wglGetProcAddress", &nargs, &cdecl);
  };
  constexpr char swap[] = "wglSwapIntervalEXT";
  memcpy(ctx.mem.base + name, swap, sizeof(swap));
  const u32 proc = lookup(name);
  check(trt_pe32_is_trap(proc) && nargs == 1 && !cdecl,
        "PE32 wglGetProcAddress returns a callable guest trap with the correct ABI");
  if (trt_pe32_is_trap(proc)) {
    memcpy(ctx.mem.base + high_name, swap, sizeof(swap));
    check(lookup(high_name) == proc, "PE32 WGL lookup reads names across high guest pages");
    const int index = (proc - TRT_PE32_TRAP_BASE) / 4;
    char module[64]{}, symbol[128]{};
    check(trt_pe32_trap_info(index, module, sizeof(module), symbol, sizeof(symbol), nullptr, nullptr) == 0 &&
          strcmp(symbol, swap) == 0, "PE32 WGL trap records the actual extension name");
    x86_mem_write32(&ctx, stack + 4, 1);
    const u32 result = x86_dispatch_import(&ctx, index, module, symbol, &nargs, &cdecl);
    check(result == 1 && nargs == 1 && !cdecl, "PE32 WGL extension dispatches through its returned address");

    constexpr char unknown[] = "glTiramisuUnknownFunction";
    memcpy(ctx.mem.base + name, unknown, sizeof(unknown));
    x86_mem_write8(&ctx, 0x80011fff, 'g');
    check(!lookup(name) && !lookup(0x80011fff) && !lookup(0),
          "PE32 WGL lookup rejects unknown, unterminated, and null names");
  }

  const auto call = [&](const char* symbol, u32 first = 0, u32 second = 0, u32 third = 0) {
    x86_mem_write32(&ctx, stack + 4, first);
    x86_mem_write32(&ctx, stack + 8, second);
    x86_mem_write32(&ctx, stack + 12, third);
    return x86_dispatch_import(&ctx, -1, "opengl32.dll", symbol, &nargs, &cdecl);
  };
  const auto contains = [&](u32 address, const char* text) {
    const auto size = static_cast<u32>(strlen(text));
    return address && x86_span_mapped(&ctx, address, size) &&
           memcmp(ctx.mem.base + address, text, size) == 0;
  };
  constexpr u32 dc = name;  // A numeric HDC can coincide with a mapped guest address.
  const u32 context = call("wglCreateContext", dc);
  check(context && call("wglMakeCurrent", dc, context) &&
        call("wglGetCurrentContext") == context && call("wglGetCurrentDC") == dc,
        "PE32 WGL round-trips an opaque context and a numeric device context");
  const u32 shared = call("wglCreateContextAttribsARB", dc, context);
  check(shared && shared != context && call("wglShareLists", context, shared),
        "PE32 WGL creates a distinct context with shared resources");
  const u32 version = call("glGetString", 0x1f02);
  check(contains(version, "4.3.0 Tiramisu") && call("glGetString", 0x1f02) == version,
        "PE32 GL version is readable and stable in guest memory");
  check(contains(call("glGetStringi", 0x1f03, 0), "GL_") &&
        !call("glGetStringi", 0x1f03, UINT32_MAX), "PE32 indexed GL extensions preserve valid and null results");
  const u32 wgl = call("wglGetExtensionsStringARB", dc);
  check(contains(wgl, "WGL_ARB_extensions_string") && call("wglGetExtensionsStringEXT") == wgl,
        "PE32 WGL extension names point to a shared readable guest string");
  check(call("wglDeleteContext", context) && !call("wglGetCurrentContext") &&
        !call("wglMakeCurrent", dc, context) && !call("wglDeleteContext", context) &&
        !call("wglCreateContextAttribsARB", dc, context), "Deleted WGL handles are rejected consistently");
  check(call("wglMakeCurrent", dc, shared) && call("wglDeleteContext", shared),
        "A shared WGL context survives the deletion of its creator");
  x86_cpu_reset(&ctx);
}

static void* test_alloc(size_t bytes, u64) {
  void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  return p == MAP_FAILED ? nullptr : p;
}
static int test_protect(void* base, size_t bytes, unsigned prot) {
  (void)base; (void)bytes; (void)prot;
  return 0;
}
static void test_release(void* base, size_t bytes) {
  if (base && bytes) munmap(base, bytes);
}
static std::vector<std::string>* g_capture_logs = nullptr;
static void test_log(const char* line) {
  if (g_capture_logs && line) g_capture_logs->emplace_back(line);
}

template <typename Fn>
static Fn resolve_fn(const char* mod, const char* sym) {
  return reinterpret_cast<Fn>(trt_resolve_module(nullptr, mod, sym, 0));
}

static void* create_test_menu(bool populate) {
  auto create=resolve_fn<void*(TRT_GUEST_ABI*)()>("user32.dll","CreateMenu");
  auto add=resolve_fn<int(TRT_GUEST_ABI*)(void*,u32,u64,const char*)>("user32.dll","AppendMenuA");
  void* h=create ? create() : nullptr;
  check(h && (!populate || (add && add(h,0,0,"File"))),"create independent guest menu");
  return h;
}

static void test_unity_loader_and_crypto() {
  struct ansi_string { u16 length, maximum; u32 pad; const char* buffer; };
  auto ldr = resolve_fn<u32(TRT_GUEST_ABI*)(void*, const ansi_string*, u32, void**)>(
      "ntdll.dll", "LdrGetProcedureAddress");
  auto midi = resolve_fn<u32(TRT_GUEST_ABI*)(void*, u32*)>("winmm.dll", "midiInGetID");
  check(ldr && midi, "native loader and MIDI input query exports resolve");
  if (ldr) {
    const char name[] = "GetLastErrorIgnored";
    const ansi_string counted{12, 12, 0, name};
    void* kernel = trt_images_synthetic_handle("kernel32.dll");
    void* address = nullptr;
    trt_SetLastError(321);
    check(ldr(kernel, &counted, 0, &address) == 0 &&
              address == trt_resolve_export("kernel32.dll", "GetLastError", 0) &&
              trt_GetLastError() == 321, "native loader honors ANSI_STRING length and last error");
    const ansi_string missing{18, 18, 0, name};
    check(ldr(kernel, &missing, 0, &address) == 0xc000007au &&
              trt_GetLastError() == 321, "native lookup miss returns NTSTATUS and preserves last error");
    void* winsock = trt_images_synthetic_handle("wsock32.dll");
    check(ldr(winsock, nullptr, 12, &address) == 0 &&
              address == trt_resolve_export("wsock32.dll", "inet_ntoa", 0),
          "native ordinal lookup reaches the real Winsock bridge");
    if (address) {
      auto format = reinterpret_cast<char*(TRT_GUEST_ABI*)(u32)>(address);
      check(strcmp(format(0x0100007fu), "127.0.0.1") == 0,
            "Winsock ordinal 12 formats an IPv4 address");
    }
  }
  if (midi) {
    u32 device = 42;
    check(midi(reinterpret_cast<void*>(uintptr_t(1)), &device) == 5 && device == 42,
          "midiInGetID rejects an invalid handle without inventing a capture device");
  }
  check(trt_abi_arg_count("ntdll.dll", "LdrGetProcedureAddress") == 4 &&
        trt_abi_arg_count("crypt32.dll", "CryptEncodeObject") == 5 &&
        trt_abi_arg_count("advapi32.dll", "CryptEncrypt") == 7 &&
        trt_abi_arg_count("advapi32.dll", "CryptImportKey") == 6,
        "PE32 loader and crypto arities are known");
  auto encode = resolve_fn<decltype(&trt_CryptEncodeObject)>("crypt32.dll", "CryptEncodeObject");
  auto import = resolve_fn<decltype(&trt_CryptImportKey)>("advapi32.dll", "CryptImportKey");
  check(encode && import && trt_resolve_export("advapi32.dll", "CryptEncrypt", 0),
        "Unity crypto exports bind to Tiramisu");
  if (encode) {
    const u8 null_parameters[] = {0x05, 0x00};
    const u8 public_key[] = {1, 2, 3};
    const trt_crypt_public_key_info info{"1.2.840.113549.1.1.1",
        {2, null_parameters}, {3, public_key}, 0};
    const u8 expected[] = {0x30, 0x15, 0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86,
        0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01, 0x05, 0x00,
        0x03, 0x04, 0x00, 0x01, 0x02, 0x03};
    const auto* type = reinterpret_cast<const char*>(uintptr_t(8));
    u32 size = 0;
    check(encode(1, type, &info, nullptr, &size) && size == sizeof(expected),
          "CryptEncodeObject supports DER size queries");
    u8 out[sizeof(expected)]{};
    size = 1;
    check(!encode(1, type, &info, out, &size) && size == sizeof(expected) &&
              trt_GetLastError() == 234 && out[0] == 0,
          "CryptEncodeObject reports the required size without writing short buffers");
    check(encode(1, type, &info, out, &size) && memcmp(out, expected, sizeof(out)) == 0,
          "CryptEncodeObject writes a valid SubjectPublicKeyInfo");
  }
  if (import) {
    const u8 short_blob[] = {8, 2, 0, 0, 0x0e, 0x66, 0, 0, 16, 0, 0, 0};
    u64 output_key = 42;
    check(!import(0xc4190001u, short_blob, sizeof(short_blob), 0, 0, &output_key) &&
              !output_key && trt_GetLastError() == 0x80090005u,
          "CryptImportKey rejects short AES key data before calling the crypto backend");
  }
}

static void test_pe32_loader_and_crypto_layout() {
  x86_context ctx{};
  x86_cpu_init(&ctx);
  if (!ctx.mem.base) {
    check(false, "reserve PE32 loader test address space");
    return;
  }
  constexpr u32 input = 0x21000, count = 0x21100, result = 0x21200;
  ctx.regs.esp = 0x30000u;
  int nargs = 0, is_cdecl = 0;
  const auto call = [&](const char* module, const char* name,
                        std::initializer_list<u32> args) {
    ctx.running = 1;
    ctx.execution = X86_EXEC_OK;
    u32 stack = ctx.regs.esp;
    x86_mem_write32(&ctx, stack, 0x10000);
    for (u32 arg : args) {
      stack += 4;
      x86_mem_write32(&ctx, stack, arg);
    }
    return x86_dispatch_import(&ctx, -1, module, name, &nargs, &is_cdecl);
  };

  memcpy(ctx.mem.base + input, "wsock32.dll", 12);
  const u32 module = call("kernel32.dll", "LoadLibraryA", {input});
  x86_mem_write32(&ctx, result, 0);
  x86_mem_write32(&ctx, result + 4, 0xdeadbeefu);
  check(module && call("ntdll.dll", "LdrGetProcedureAddress", {module, 0, 12, result}) == 0 &&
            nargs == 4 && !is_cdecl && x86_mem_read32(&ctx, result) >= 0xf0000000u &&
            x86_mem_read32(&ctx, result + 4) == 0xdeadbeefu,
        "PE32 LdrGetProcedureAddress returns a guest trap and writes exactly four bytes");
  const u32 formatted = call("wsock32.dll", "#12", {0x0100007fu});
  check(formatted && nargs == 1 && strcmp(reinterpret_cast<const char*>(
            ctx.mem.base + formatted), "127.0.0.1") == 0,
        "PE32 Winsock ordinal 12 returns a guest-addressable string");

  memcpy(ctx.mem.base + input + 16, "abc", 3);
  x86_mem_write32(&ctx, input, 3);
  x86_mem_write32(&ctx, input + 4, input + 16);
  x86_mem_write32(&ctx, count, 5);
  const u8 der[] = {4, 3, 97, 98, 99};
  check(call("crypt32.dll", "CryptEncodeObject", {1, 25, input, result, count}) == 1 &&
            nargs == 5 && !is_cdecl && x86_mem_read32(&ctx, count) == sizeof(der) &&
            memcmp(ctx.mem.base + result, der, sizeof(der)) == 0,
        "PE32 CryptEncodeObject marshals a 32-bit blob and writes a DER octet string");
  x86_mem_free(&ctx);
}

static void test_handles_and_sync() {
  check(trt_resolve_module(nullptr, "kernel32legacy.dll", "GetCurrentProcessId", 0) != nullptr,
        "kernel32legacy aliases kernel32");
  auto load = resolve_fn<void*(TRT_STDCALL*)(const u16*)>("kernel32.dll", "LoadLibraryW");
  auto proc = resolve_fn<void*(TRT_STDCALL*)(void*, const char*)>("kernel32.dll", "GetProcAddress");
  const u16 legacy[] = {'k','e','r','n','e','l','3','2','l','e','g','a','c','y','.','d','l','l',0};
  void* legacy_handle = load ? load(legacy) : nullptr;
  check(legacy_handle && proc && proc(legacy_handle, "GetCurrentProcessId") ==
        trt_resolve_export("kernel32.dll", "GetCurrentProcessId", 0),
        "dynamic kernel32legacy handle uses guarded kernel32 exports");
  auto get_module = resolve_fn<void*(TRT_STDCALL*)(const u16*)>("kernel32.dll", "GetModuleHandleW");
  const u16 msvcp[] = {'M','S','V','C','P','1','4','0','.','D','L','L',0};
  const u16 other[] = {'o','t','h','e','r','.','d','l','l',0};
  static bool msvcp_loaded = false;
  static int runtime_queries = 0;
  static int export_token = 0;
  trt_set_system_module_loader([](const char* module, bool allow_load) {
    ++runtime_queries;
    if (strcmp(module, "msvcp140_app.dll") != 0) return false;
    if (allow_load) msvcp_loaded = true;
    return msvcp_loaded;
  });
  trt_set_system_loader([](const char* module, const char* symbol) -> void* {
    // Mirror production system_bind_impl: asking the real runtime for a
    // symbol loads it on demand.
    if (strcmp(module, "msvcp140_app.dll") == 0) msvcp_loaded = true;
    return msvcp_loaded && strcmp(module, "msvcp140_app.dll") == 0 &&
           strcmp(symbol, "_Thrd_id") == 0 ? &export_token : nullptr;
  });
  // Geometry Dash (run 5): msvcp140.dll now has a SYSTEM table filling the
  // gap symbols the console's msvcp140_app.dll does not export (17 telemetry
  // records list them missing on 0.2.27.0/0.2.32.0). The table is consulted
  // AFTER the real runtime (module_table.cpp TRT_ROUTE_SYSTEM), so the host
  // runtime still wins for every symbol it provides. What the checks below
  // now encode: the table handle exists without loading the host runtime,
  // and runtime-only symbols still come from the runtime.
  check(get_module && get_module(msvcp) != nullptr && !msvcp_loaded,
        "GetModuleHandleW returns the MSVCP table handle without loading the host runtime");
  void* crt = load ? load(msvcp) : nullptr;
  void* thrd_id = crt && proc ? proc(crt, "_Thrd_id") : nullptr;
  void* cnd = crt && proc ? proc(crt, "_Cnd_broadcast") : nullptr;
  void* missing = crt && proc ? proc(crt, "missing_export") : nullptr;
  check(crt && thrd_id == &export_token && cnd != nullptr && missing == nullptr &&
        get_module(msvcp) == crt && msvcp_loaded,
        "LoadLibraryW and GetProcAddress use the same MSVCP system alias; table fills gaps the runtime lacks");
  const int queries = runtime_queries;
  check(load && load(other) == nullptr && runtime_queries == queries,
        "unknown DLLs never enter the MSVCP system runtime allowlist");
  trt_set_system_loader(nullptr);
  trt_set_system_module_loader(nullptr);
  void* crt2 = load ? load(msvcp) : nullptr;
  void* thrd_id2 = crt2 && proc ? proc(crt2, "_Thrd_id") : nullptr;
  void* cnd2 = crt2 && proc ? proc(crt2, "_Cnd_broadcast") : nullptr;
  void* missing2 = crt2 && proc ? proc(crt2, "missing_export") : nullptr;
  // Run 34: _Thrd_id is no longer runtime-only -- the MSVCP140 fallback
  // table now fills it (Geometry Dash needs it), so it resolves from the
  // table without the host runtime. Symbols the table does not have still
  // do not resolve.
  check(crt2 != nullptr && thrd_id2 != nullptr && cnd2 != nullptr && missing2 == nullptr,
        "MSVCP table still serves gap symbols without the host runtime; unknown symbols still do not resolve");
  auto fn_ideal = resolve_fn<int(TRT_STDCALL*)(void*, void*)>(
      "kernel32.dll", "GetThreadIdealProcessorEx");
  check(fn_ideal != nullptr, "GetThreadIdealProcessorEx resolves");
  if (fn_ideal) {
    u8 pnum[8] = {0};
    check(fn_ideal(nullptr, pnum) == 0,
          "NULL thread handle rejected honestly");
    check(fn_ideal((void*)(uintptr_t)-2, pnum) != 0,
          "pseudo current thread handle succeeds");
  }
  auto fn_comm = resolve_fn<int(TRT_STDCALL*)(void*, void*)>(
      "kernel32.dll", "GetCommState");
  check(fn_comm != nullptr, "GetCommState resolves");
  if (fn_comm) {
    u8 dcb[32] = {0};
    check(fn_comm((void*)(uintptr_t)0x5B000001ULL, dcb) == 0,
          "GetCommState rejects synthetic handle honestly");
  }

  auto fn_app = resolve_fn<u32(TRT_STDCALL*)(void*, u32*)>(
      "kernel32.dll", "AppPolicyGetWindowingModel");
  check(fn_app != nullptr, "AppPolicyGetWindowingModel resolves");
  if (fn_app) {
    u32 wm = 0;
    check(fn_app((void*)(uintptr_t)-4, &wm) == 0 && wm == 2u,
          "AppPolicyGetWindowingModel returns WindowingModel_ClassicDesktop");
  }

  // Named mutex reset prevents stale ERROR_ALREADY_EXISTS across launches.
  auto fn_mutex = resolve_fn<void*(TRT_STDCALL*)(void*, int, const u16*)>(
      "kernel32.dll", "CreateMutexW");
  auto fn_close = resolve_fn<int(TRT_STDCALL*)(void*)>("kernel32.dll", "CloseHandle");
  auto fn_gle = resolve_fn<u32(TRT_STDCALL*)(void)>("kernel32.dll", "GetLastError");
  auto fn_sle = resolve_fn<void(TRT_STDCALL*)(u32)>("kernel32.dll", "SetLastError");
  if (fn_mutex && fn_close && fn_gle && fn_sle) {
    const u16 mname[] = {'U','n','i','t','y','M','u','t','e','x',0};
    void* h1 = fn_mutex(nullptr, 0, mname);
    check(h1 != nullptr, "first CreateMutexW succeeds");
    trt_sync_reset_launch_stats();
    fn_sle(0);
    void* h2 = fn_mutex(nullptr, 0, mname);
    check(h2 != nullptr && fn_gle() != 183u,
          "CreateMutexW after trt_sync_reset_launch_stats is clean");
    fn_close(h1);
    fn_close(h2);
  }

  auto fn_gwtpid = resolve_fn<u32(TRT_STDCALL*)(void*, u32*)>(
      "user32.dll", "GetWindowThreadProcessId");
  auto fn_pid = resolve_fn<u32(TRT_STDCALL*)(void)>(
      "kernel32.dll", "GetCurrentProcessId");
  if (fn_gwtpid && fn_pid) {
    auto fn_desktop = resolve_fn<void*(TRT_STDCALL*)(void)>(
        "user32.dll", "GetDesktopWindow");
    u32 pid = 0;
    const u32 tid = fn_desktop ? fn_gwtpid(fn_desktop(), &pid) : 0;
    check(tid != 0 && pid == fn_pid(),
          "GetWindowThreadProcessId returns guest PID");
    pid = 0xFFFFFFFFu;
    check(fn_gwtpid((void*)(uintptr_t)0x1234, &pid) == 0 && pid == 0,
          "GetWindowThreadProcessId rejects invented handle");
  }

  check(trt_ucrt_open_osfhandle(0x70000001LL, 0) == -1,
        "_open_osfhandle rejects synthetic handle safely");
  check(trt_ucrt_open_osfhandle(-1LL, 0) == -1,
        "_open_osfhandle rejects INVALID_HANDLE_VALUE");
  check(trt_ucrt_open_osfhandle(-10LL, 0) >= 0,
        "_open_osfhandle accepts STD_INPUT_HANDLE");
  check(trt_resolve_module(nullptr, "api-ms-win-crt-stdio-l1-1-0.dll",
                           "_open_osfhandle", 0) == (void*)&trt_ucrt_open_osfhandle,
        "api-ms-win-crt-stdio!_open_osfhandle routes to safe wrapper");
  check(trt_resolve_module(nullptr, "ucrtbase", "_open_osfhandle", 0) ==
        (void*)&trt_ucrt_open_osfhandle,
        "extensionless UCRT forwards to guarded handle adoption");
}

static void test_crt_descriptor_ownership() {
  auto open_file = resolve_fn<void*(TRT_STDCALL*)(const char*, u32, u32, void*, u32, u32, void*)>(
      "kernel32.dll", "CreateFileA");
  auto close_file = resolve_fn<int(TRT_STDCALL*)(void*)>("kernel32.dll", "CloseHandle");
  auto get_error = resolve_fn<u32(TRT_STDCALL*)()>("kernel32.dll", "GetLastError");
  auto wine_ver = resolve_fn<const char*(TRT_GUEST_ABI*)()>("ntdll.dll", "wine_get_version");
  check(wine_ver != nullptr, "ntdll!wine_get_version resolves");
  if (wine_ver) {
    const char* v = wine_ver();
    check(v != nullptr && v[0] != '\0', "wine_get_version returns a version string");
  }
  auto nt_close = resolve_fn<u32(TRT_GUEST_ABI*)(void*)>("ntdll.dll", "NtClose");
  auto adopt = resolve_fn<i32(TRT_GUEST_ABI*)(i64, i32)>("msvcrt.dll", "_open_osfhandle");
  auto read_fd = resolve_fn<i32(TRT_GUEST_ABI*)(i32, void*, u32)>("msvcrt.dll", "_read");
  auto close_fd = resolve_fn<i32(TRT_GUEST_ABI*)(i32)>("msvcrt.dll", "_close");
  auto fdopen = resolve_fn<void*(TRT_GUEST_ABI*)(i32, const char*)>("msvcrt.dll", "_fdopen");
  auto fileno = resolve_fn<i32(TRT_GUEST_ABI*)(void*)>("msvcrt.dll", "_fileno");
  auto fclose = resolve_fn<i32(TRT_GUEST_ABI*)(void*)>("msvcrt.dll", "fclose");
  auto reopen = resolve_fn<i32(TRT_GUEST_ABI*)(void**, const char*, const char*, void*)>(
      "msvcrt.dll", "freopen_s");
  const bool bound = open_file && close_file && get_error && nt_close && adopt &&
                     read_fd && close_fd && fdopen && fileno && fclose && reopen;
  check(bound, "descriptor lifecycle exports resolve");
  if (!bound) return;

  char filename[] = ".telemetry-crt-XXXXXX";
  const int seed = mkstemp(filename);
  check(seed >= 0, "create local VFS file for CRT adoption");
  if (seed < 0) return;
  check(write(seed, "test", 4) == 4, "write descriptor test fixture");
  close(seed);
  char path[64];
  snprintf(path, sizeof(path), "Z:\\%s", filename);
  void* file = open_file(path, 0x80000000u, 1, nullptr, 3, 0, nullptr);
  unlink(filename);
  check(file && file != (void*)(uintptr_t)-1, "open read-only VFS file");
  if (!file || file == (void*)(uintptr_t)-1) return;

  const i64 handle = (i64)(uintptr_t)file;
  const int failed_fd = adopt(handle, 2); // _O_RDWR on a read-only file
  check(failed_fd == -1, "incompatible descriptor mode fails without adopting the original");
  if (failed_fd >= 0) {
    // An older implementation can register a second owner of the same stream.
    return;
  }
  const int fd = adopt(handle, 0);
  const int stream_fd = adopt(handle, 0);
  const int reopen_fd = adopt(handle, 0);
  check(fd >= 3, "adopt a read-only VFS file into the legacy CRT");
  check(close_file(file) == 1, "close original VFS file after CRT adoption");
  check(close_file(file) == 0 && get_error() == 6 && nt_close(file) == 0xC0000008u,
        "Win32 and NT return invalid handle after the VFS file closes");
  check(adopt(handle, 0) == -1, "CRT rejects a retired VFS file handle");
  if (fd >= 3) {
    char bytes[4]{};
    check(read_fd(fd, bytes, sizeof(bytes)) == 4 && memcmp(bytes, "test", 4) == 0,
          "adopted descriptor survives closing the original VFS file");
    check(close_fd(fd) == 0 && close_fd(fd) == -1,
          "close releases a descriptor without a stream and rejects a duplicate close");
  }
  check(stream_fd >= 3 && fdopen(stream_fd, "r+b") == nullptr,
        "fdopen rejects a stream mode incompatible with the descriptor");
  void* stream = stream_fd >= 3 ? fdopen(stream_fd, "rb") : nullptr;
  check(stream && fileno(stream) == stream_fd, "fdopen retains the guest descriptor number");
  if (stream && fileno(stream) == stream_fd) {
    check(fdopen(stream_fd, "rb") == nullptr, "fdopen refuses a second owner");
    check(fclose(stream) == 0 && close_fd(stream_fd) == -1,
          "fclose retires the associated descriptor");
  }

  stream = reopen_fd >= 3 ? fdopen(reopen_fd, "rb") : nullptr;
  check(stream != nullptr, "attach the stream used for the failed reopen test");
  if (stream && fileno(stream) == reopen_fd) {
    void* reopened = stream;
    check(reopen(&reopened, path, "rb", stream) == ENOENT && !reopened,
          "freopen_s reports a missing path and clears the output");
    check(fileno(stream) == -1 && close_fd(reopen_fd) == -1,
          "failed reopen retires both the stream and its descriptor");
  }
}

static void test_shell_settings() {
  auto settings = resolve_fn<void(TRT_STDCALL*)(u32*, u32)>("shell32.dll", "SHGetSettings");
  auto create = resolve_fn<int(TRT_STDCALL*)(u64, const u16*, u32, void*, u32, u32, void*, void**, u32*)>(
      "advapi32.dll", "RegCreateKeyExW");
  auto set = resolve_fn<int(TRT_STDCALL*)(u64, const char*, u32, u32, const u8*, u32)>(
      "advapi32.dll", "RegSetValueExA");
  auto close_key = resolve_fn<int(TRT_STDCALL*)(u64)>("advapi32.dll", "RegCloseKey");
  check(settings && create && set && close_key, "shell options and registry exports resolve");
  if (!settings || !create || !set || !close_key) return;

  // The PE32 fixture below uses the same isolated registry.
  char filename[] = ".telemetry-registry-XXXXXX";
  const int seed = mkstemp(filename);
  check(seed >= 0, "create isolated registry fixture");
  if (seed < 0) return;
  close(seed);
  u16 hive[64] = {'Z', ':', '\\'};
  for (size_t i = 0; filename[i]; ++i) hive[i + 3] = (u8)filename[i];
  trt_registry_set_hive_path(hive);

  {
    x86_context ctx{};
    x86_cpu_init(&ctx);
    if (x86_mem_commit(&ctx, 0x10000, 0x10000)) {
      check(false,"PE32 registry memory");
    } else {
      ctx.regs.esp = 0x1f000;
      auto call = [&](const char* name, std::initializer_list<u32> args) -> u32 {
        auto fn = resolve_fn<void*>("advapi32.dll",name);
        u32 va = trt_pe32_bind_dynamic("advapi32",name,0,fn);
        if (!fn || !trt_pe32_is_trap(va)) return 127;
        u32 off = 4;
        for (auto arg : args) { x86_mem_write32(&ctx,ctx.regs.esp+off,arg); off += 4; }
        int count = -1, caller = -1;
        auto rc = x86_dispatch_import(&ctx,(va-TRT_PE32_TRAP_BASE)/4,"advapi32",name,&count,&caller);
        check(count == (int)args.size() && !caller,"PE32 registry stdcall argument count");
        return rc;
      };
      constexpr u32 path=0x11000, handle=0x12000, disp=0x13000, length=0x14000;
      memcpy(ctx.mem.base+path,"AbiProbe",9);
      x86_mem_write32(&ctx,handle+4,0xa55aa55au);
      check(call("RegCreateKeyExA",{0x80000001u,path,0,0,0,2,0,handle,disp}) == 0 &&
            x86_mem_read32(&ctx,handle+4) == 0xa55aa55au && x86_mem_read32(&ctx,disp) == 1,
            "PE32 create writes a four-byte HKEY and separate disposition");
      close_key(x86_mem_read32(&ctx,handle));
      x86_mem_write32(&ctx,handle,0);
      check(call("RegOpenKeyExA",{0x80000001u,path,0,2,handle}) == 0 &&
            x86_mem_read32(&ctx,handle) && x86_mem_read32(&ctx,handle+4) == 0xa55aa55au,
            "PE32 open preserves the adjacent DWORD");
      close_key(x86_mem_read32(&ctx,handle));
      memcpy(ctx.mem.base+path,"AbiProbe",9);
      auto put_value = resolve_fn<int(TRT_GUEST_ABI*)(u64,const char*,u32,u32,const u8*,u32)>(
          "advapi32.dll","RegSetValueExA");
      check(call("RegOpenKeyExA",{0x80000001u,path,0,2,handle})==0 &&
            put_value && put_value(x86_mem_read32(&ctx,handle),"Mode",0,1,(const u8*)"day",4)==0,
            "PE32 opens private key to seed a REG_SZ");
      const u32 h = x86_mem_read32(&ctx,handle);
      constexpr u32 name=0x15000, data=0x16000, bytes=0x17000;
      memcpy(ctx.mem.base+name,"Mode",5);
      x86_mem_write32(&ctx,bytes,3);
      x86_mem_write32(&ctx,data,0xaaaaaaaa);
      check(call("RegGetValueA",{h,0,name,0x20000002,0,data,bytes})==234 &&
            x86_mem_read32(&ctx,bytes)==4 && x86_mem_read32(&ctx,data)==0xaa000000,
            "PE32 type filter and zero-on-failure respect original buffer");
      check(call("RegGetValueA",{h,0,name,0x10,0,data,bytes})==1630 &&
            call("RegGetValueA",{h,0,name,2,0,data,bytes})==0 &&
            !memcmp(ctx.mem.base+data,"day",4),"PE32 rejects DWORD filter, reads ANSI string");
      x86_mem_write32(&ctx,length,16);
      x86_mem_write32(&ctx,bytes,8);
      check(call("RegEnumValueW",{h,0,name,length,0,0,data,bytes})==0 &&
            x86_mem_read32(&ctx,length)==4 && x86_mem_read32(&ctx,bytes)==8 &&
            !memcmp(ctx.mem.base+name,u"Mode",10) && !memcmp(ctx.mem.base+data,u"day",8),
            "PE32 enumeration separates character count from byte size");
      close_key(h);
      x86_mem_write32(&ctx,length,256);
      check(call("RegEnumKeyExW",{0x80000001u,0,path,length,0,0,0,0}) == 0 &&
            x86_mem_read32(&ctx,length) > 0 && x86_mem_read32(&ctx,length) < 256,
            "PE32 wide enum receives guest capacity pointer");
      // The interpreter normally maps the full 4 GiB. Explicitly mark
      // the second page unavailable, then also test the real arena limit.
      memcpy(ctx.mem.base+path,"AbiProbe",9);
      ctx.mem.map[0] &= ~(1ull << 32);
      check(!x86_span_mapped(&ctx,0x1fffe,4) &&
            call("RegOpenKeyExA",{0x80000001u,path,0,2,0x1fffe}) == 87,
            "PE32 rejects split output slot");
      ctx.mem.map[0] |= 1ull << 32;
      check(call("RegOpenKeyExA",{0x80000001u,path,0,2,0xfffffffeu}) == 87,
            "PE32 rejects output wrapping past the end of the guest arena");
    }
    x86_cpu_reset(&ctx);
  }
  u32 state = 0x8000u;
  settings(&state, 0x2002u);
  check(state == 0x8800u, "shell option defaults preserve unrequested bits");

  constexpr char advanced[] = "Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced";
  u16 key_name[sizeof(advanced)]{};
  for (size_t i = 0; i < sizeof(advanced); ++i) key_name[i] = (u8)advanced[i];
  void* key = nullptr;
  check(create(0x80000001u, key_name, 0, nullptr, 0, 2, nullptr, &key, nullptr) == 0,
        "create guest Explorer preferences");
  if (key) {
    const u32 hide_extensions = 0, show_hidden = 1;
    check(set((uintptr_t)key, "HideFileExt", 0, 4, (const u8*)&hide_extensions, 4) == 0 &&
          set((uintptr_t)key, "Hidden", 0, 4, (const u8*)&show_hidden, 4) == 0,
          "write guest Explorer preferences");
    settings(&state, 0x0003u);
    check(state == 0x8803u, "shell settings reflect registry and invert HideFileExt");
    close_key((uintptr_t)key);
  }
  unlink(filename);
}

static void test_abi_and_pe32_crt() {
  check(trt_abi_arg_count("msvcrt.dll", "_CIpow") == 0 &&
            x86_is_cdecl("msvcrt.dll", "_CIpow") == 1,
        "_CIpow ABI");
  check(trt_abi_arg_count("MSVCRT.dll", "__p__fmode") == 0 &&
            x86_is_cdecl("MSVCRT.dll", "__p__fmode") == 1,
        "__p__fmode ABI (Sekiro MSVCRT, uppercase)");
  check(trt_abi_arg_count("msvcrt.dll", "__p__commode") == 0 &&
            x86_is_cdecl("msvcrt.dll", "__p__commode") == 1,
        "__p__commode ABI");
  check(trt_abi_arg_count("msvcrt.dll", "__p__acmdln") == 0 &&
            x86_is_cdecl("msvcrt.dll", "__p__acmdln") == 1,
        "__p__acmdln ABI");
  check(trt_abi_arg_count("msvcrt.dll", "_adjust_fdiv") == 0 &&
            x86_is_cdecl("msvcrt.dll", "_adjust_fdiv") == 1,
        "_adjust_fdiv ABI");
  check(trt_abi_arg_count("msvcrt.dll", "_ftol") == 0 &&
            x86_is_cdecl("msvcrt.dll", "_ftol") == 1,
        "_ftol ABI");
  check(trt_abi_arg_count("user32.dll", "WINNLSEnableIME") == 2 &&
            x86_is_cdecl("user32.dll", "WINNLSEnableIME") == 0,
        "WINNLSEnableIME stdcall ABI");
  check(trt_abi_arg_count("ntdll.dll", "wine_get_version") == 0,
        "wine_get_version ABI");
  check(trt_abi_arg_count("api-ms-win-crt-math-l1-1-0.dll", "_libm_sse2_pow_precise") == 0 &&
            x86_is_cdecl("api-ms-win-crt-math-l1-1-0.dll", "_libm_sse2_pow_precise") == 1,
        "_libm_sse2_pow_precise ABI");
  check(trt_abi_arg_count("VCRUNTIME140.dll", "_except_handler4_common") == 6 &&
            x86_is_cdecl("VCRUNTIME140.dll", "_except_handler4_common") == 1,
        "_except_handler4_common ABI");
  check(trt_abi_arg_count("VCRUNTIME140.dll", "_CxxThrowException") == 2 &&
            x86_is_cdecl("VCRUNTIME140.dll", "_CxxThrowException") == 0,
        "_CxxThrowException stdcall ABI");
  check(trt_abi_arg_count("MSVCP140.dll",
            "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@N@Z") == 2 &&
            x86_is_cdecl("MSVCP140.dll",
            "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@N@Z") == 0,
        "basic_ostream::operator<<(double) thiscall ABI");
  check(trt_abi_arg_count("MSVCP140.dll",
            "?seekpos@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE?AV?$fpos@U_Mbstatet@@@2@V32@H@Z") == 8,
        "basic_streambuf::seekpos fpos by-val + sret ABI");
  check(trt_abi_arg_count("MSVCP140.dll",
            "?out@?$codecvt@DDU_Mbstatet@@@std@@QBEHAAU_Mbstatet@@PBD1AAPBDPAD3AAPAD@Z") == 7,
        "codecvt::out ABI");
  check(trt_abi_arg_count("MSVCP140.dll", "?setprecision@std@@YA?AU?$_Smanip@_J@1@_J@Z") == 3 &&
            x86_is_cdecl("MSVCP140.dll", "?setprecision@std@@YA?AU?$_Smanip@_J@1@_J@Z") == 1,
        "setprecision sret+_J cdecl ABI");
  check(trt_abi_arg_count("d3dx9_42.dll", "D3DXMatrixTranslation") >= 0,
        "d3dx9_42 D3DXMatrixTranslation ABI");
  check(trt_abi_arg_count("d3dx9_41.dll", "D3DXSaveSurfaceToFileInMemory") == 5,
        "d3dx9_41 D3DXSaveSurfaceToFileInMemory ABI");
  check(trt_abi_arg_count("d3dx9_43.dll", "D3DXCreateTextureFromFileExA") == 14 &&
            trt_abi_arg_count("d3dx9_43.dll", "D3DXSaveTextureToFileInMemory") == 5 &&
            trt_abi_arg_count("d3dx9_43.dll", "D3DXSaveTextureToFileW") == 5 &&
            trt_abi_arg_count("d3dx9_43.dll", "D3DXCreateEffect") == 9,
        "Monaco d3dx9_43 ABI");
  check(trt_abi_arg_count("mss32.dll", "_AIL_sample_buffer_info@20") == 5 &&
            x86_is_cdecl("mss32.dll", "_AIL_sample_buffer_info@20") == 0,
        "mss32 @20 stdcall ABI");
  check(trt_abi_arg_count("shlwapi.dll", "StrFormatKBSizeA") == 4,
        "StrFormatKBSizeA PE32 64-bit arg ABI");

  // Exercise live x86_dispatch_import paths on a guest context.
  x86_context ctx{};
  x86_cpu_init(&ctx);
  check(x86_mem_commit(&ctx, 0x00010000u, 0x40000u) == 0, "commit guest code/stack");
  ctx.regs.esp = 0x0003F000u;
  ctx.regs.eip = 0xF0000010u; // synthetic trap VA
  ctx.regs.fs_base = 0x00030000u;
  x86_mem_write32(&ctx, ctx.regs.fs_base, 0xFFFFFFFFu);

  int nargs = 0, is_cdecl = 0;

  // x87 _CIpow(ST(1)=2.0, ST(0)=10.0) -> pops once, ST(0) = 1024.0
  ctx.regs.fpu_top = 6;
  ctx.regs.fpu[7] = 2.0;
  ctx.regs.fpu[6] = 10.0;
  ctx.regs.fpu_tags[6] = 0;
  ctx.regs.fpu_tags[7] = 0;
  x86_dispatch_import(&ctx, -1, "msvcrt.dll", "_CIpow", &nargs, &is_cdecl);
  check((ctx.regs.fpu_top & 7) == 7 && std::fabs(ctx.regs.fpu[7] - 1024.0) < 1e-6,
        "_CIpow computes 2^10 in ST(0)");

  // Sekiro MSVCRT data exports: stable guest cells, CRT defaults.
  uint32_t fmode = x86_dispatch_import(&ctx, -1, "MSVCRT.dll", "__p__fmode",
                                       &nargs, &is_cdecl);
  check(fmode != 0 && x86_mem_read32(&ctx, fmode) == 0x4000u,
        "__p__fmode points at a cell holding _O_TEXT (0x4000)");
  x86_mem_write32(&ctx, fmode, 0x8000u); // guest _set_fmode writes through
  uint32_t fmode2 = x86_dispatch_import(&ctx, -1, "MSVCRT.dll", "__p__fmode",
                                        &nargs, &is_cdecl);
  check(fmode2 == fmode && x86_mem_read32(&ctx, fmode) == 0x8000u,
        "__p__fmode returns the same cell across calls (write coherent)");
  uint32_t commode = x86_dispatch_import(&ctx, -1, "msvcrt.dll", "__p__commode",
                                         &nargs, &is_cdecl);
  check(commode != 0 && commode != fmode &&
            x86_mem_read32(&ctx, commode) == 0u,
        "__p__commode points at a distinct cell holding 0");
  uint32_t acmdln = x86_dispatch_import(&ctx, -1, "msvcrt.dll", "__p__acmdln",
                                        &nargs, &is_cdecl);
  uint32_t cmd = acmdln ? x86_mem_read32(&ctx, acmdln) : 0;
  check(acmdln != 0 && cmd != 0 && ctx.mem.base[cmd] != 0,
        "__p__acmdln points at a cell holding the command line");

  uint32_t wine_ver = x86_dispatch_import(&ctx, -1, "ntdll.dll", "wine_get_version",
                                          &nargs, &is_cdecl);
  check(wine_ver != 0 &&
            strcmp(reinterpret_cast<const char*>(ctx.mem.base + wine_ver), "9.0") == 0,
        "wine_get_version returns guest copy of 9.0");

  ctx.regs.esp = 0x0003F000u;
  x86_mem_write32(&ctx, ctx.regs.esp, 0x00401000u);
  x86_mem_write32(&ctx, ctx.regs.esp + 4, 0u);
  x86_mem_write32(&ctx, ctx.regs.esp + 8, 1u);
  uint32_t ime_ret = x86_dispatch_import(&ctx, -1, "user32.dll", "WINNLSEnableIME",
                                         &nargs, &is_cdecl);
  check(ime_ret == 1u, "WINNLSEnableIME returns TRUE");

  // _adjust_fdiv is a no-op (emulator FPU is already host double).
  // (ctx.running is 0 here: x86_cpu_init memsets the context and this
  // function only sets running=1 later, in the RaiseException section,
  // so assert on the dispatch return value, not on running.)
  uint32_t adj = x86_dispatch_import(&ctx, -1, "msvcrt.dll", "_adjust_fdiv",
                                     &nargs, &is_cdecl);
  check(adj == 0u && ctx.execution == 0,
        "_adjust_fdiv returns 0 and does not stop the guest");

  // _ftol: ST(0) truncated toward zero, fistp pops the stack.
  ctx.regs.fpu_top = 6;
  ctx.regs.fpu[6] = 3.7;
  ctx.regs.fpu_tags[6] = 0;
  uint32_t ft = x86_dispatch_import(&ctx, -1, "msvcrt.dll", "_ftol",
                                    &nargs, &is_cdecl);
  check(ft == 3u && (ctx.regs.fpu_top & 7) == 7,
        "_ftol truncates 3.7 -> 3 and pops ST(0)");
  ctx.regs.fpu_top = 6;
  ctx.regs.fpu[6] = -2.9;
  ctx.regs.fpu_tags[6] = 0;
  ft = x86_dispatch_import(&ctx, -1, "msvcrt.dll", "_ftol", &nargs, &is_cdecl);
  check(ft == 0xFFFFFFFEu && (ctx.regs.fpu_top & 7) == 7,
        "_ftol truncates -2.9 -> -2 and pops ST(0)");
  ctx.regs.fpu_top = 6;
  ctx.regs.fpu[6] = 1e20;
  ctx.regs.fpu_tags[6] = 0;
  ft = x86_dispatch_import(&ctx, -1, "msvcrt.dll", "_ftol", &nargs, &is_cdecl);
  check(ft == 0x80000000u, "_ftol out-of-range -> indefinite 0x80000000");

  // SSE2 _libm_sse2_pow_precise(xmm0=3.0, xmm1=4.0) -> xmm0 == 81.0
  double d0 = 3.0, d1 = 4.0, dr = 0.0;
  memcpy(ctx.regs.xmm[0], &d0, 8);
  memcpy(ctx.regs.xmm[1], &d1, 8);
  x86_dispatch_import(&ctx, -1, "api-ms-win-crt-math-l1-1-0.dll",
                      "_libm_sse2_pow_precise", &nargs, &is_cdecl);
  memcpy(&dr, ctx.regs.xmm[0], 8);
  check(std::fabs(dr - 81.0) < 1e-6, "_libm_sse2_pow_precise computes 3^4");

  // _setjmp3 + longjmp
  uint32_t jmpbuf = 0x00020000u;
  uint32_t ret_va = 0x00010500u;
  x86_mem_write8(&ctx, ret_va, 0x90); // valid guest code byte
  ctx.regs.ebp = 0x11112222u;
  ctx.regs.ebx = 0x33334444u;
  ctx.regs.esp = 0x0003F000u;
  x86_mem_write32(&ctx, ctx.regs.esp, ret_va);
  x86_mem_write32(&ctx, ctx.regs.esp + 4u, jmpbuf);
  x86_mem_write32(&ctx, ctx.regs.esp + 8u, 0u);
  x86_dispatch_import(&ctx, -1, "msvcrt.dll", "_setjmp3", &nargs, &is_cdecl);

  ctx.regs.ebp = 0xDEADBEEFu;
  ctx.regs.esp = 0x0003E800u;
  x86_mem_write32(&ctx, ctx.regs.esp, 0x00010600u);
  x86_mem_write32(&ctx, ctx.regs.esp + 4u, jmpbuf);
  x86_mem_write32(&ctx, ctx.regs.esp + 8u, 77u);
  x86_dispatch_import(&ctx, -1, "msvcrt.dll", "longjmp", &nargs, &is_cdecl);
  check(ctx.regs.eip == ret_va && ctx.regs.esp == 0x0003F004u &&
            ctx.regs.ebp == 0x11112222u && ctx.regs.eax == 77u,
        "longjmp restores EIP, ESP, callee-saved regs, and val");

  // RaiseException(0x406D1388) ignored cleanly; unhandled halts cleanly.
  ctx.regs.eip = 0xF0000010u;
  ctx.running = 1;
  x86_mem_write32(&ctx, ctx.regs.esp, ret_va);
  x86_mem_write32(&ctx, ctx.regs.esp + 4u, 0x406D1388u);
  x86_dispatch_import(&ctx, -1, "kernel32.dll", "RaiseException", &nargs, &is_cdecl);
  check(ctx.running == 1, "SetThreadName exception swallowed cleanly");

  x86_mem_write32(&ctx, ctx.regs.esp + 4u, 0xE06D7363u);
  x86_mem_write32(&ctx, ctx.regs.esp + 8u, 1u);
  x86_mem_write32(&ctx, ctx.regs.esp + 12u, 0u);
  x86_mem_write32(&ctx, ctx.regs.esp + 16u, 0u);
  x86_dispatch_import(&ctx, -1, "kernel32.dll", "RaiseException", &nargs, &is_cdecl);
  check(ctx.running == 0 && ctx.execution == X86_EXEC_GUEST_ERROR,
        "unhandled RaiseException stops interpreter cleanly");

  // StrFormatKBSizeA in PE32 packs 64-bit arg across args[0..1].
  ctx.running = 1;
  uint32_t str_va = 0x00021000u;
  x86_mem_write32(&ctx, ctx.regs.esp + 4u, 2048u);
  x86_mem_write32(&ctx, ctx.regs.esp + 8u, 0u);
  x86_mem_write32(&ctx, ctx.regs.esp + 12u, str_va);
  x86_mem_write32(&ctx, ctx.regs.esp + 16u, 64u);
  x86_dispatch_import(&ctx, -1, "shlwapi.dll", "StrFormatKBSizeA", &nargs, &is_cdecl);
  check(strcmp((const char*)(ctx.mem.base + str_va), "2 KB") == 0,
        "PE32 StrFormatKBSizeA formats 2048 -> 2 KB");

  x86_mem_write32(&ctx, str_va, 0x9000u);
  x86_mem_write32(&ctx, ctx.regs.esp + 4u, str_va);
  x86_mem_write32(&ctx, ctx.regs.esp + 8u, 0x4000u);
  x86_dispatch_import(&ctx, -1, "shell32.dll", "SHGetSettings", &nargs, &is_cdecl);
  check(nargs == 2 && !is_cdecl && x86_mem_read32(&ctx, str_va) == 0x8000u,
        "PE32 SHGetSettings uses the guest output buffer and stdcall ABI");

  x86_mem_free(&ctx);
}

static void test_game_api_resolutions() {
  struct mod_sym { const char* mod; const char* sym; };
  static const mod_sym k_must_resolve[] = {
      {"ntdll.dll", "wine_get_version"},
      {"USER32.dll", "WINNLSEnableIME"},
      {"mss32.dll", "_AIL_mem_alloc_lock@4"},
      {"mss32.dll", "_AIL_sample_buffer_ready@4"},
      {"mss32.dll", "_AIL_init_sample@12"},
      {"mss32.dll", "_AIL_set_sample_channel_levels@12"},
      {"mss32.dll", "_AIL_sample_buffer_info@20"},
      {"d3dx9_42.dll", "D3DXMatrixTranslation"},
      {"d3dx9_42.dll", "D3DXVec3TransformCoord"},
      {"d3dx9_42.dll", "D3DXCreateMatrixStack"},
      {"d3dx9_41.dll", "D3DXMatrixPerspectiveRH"},
      {"d3dx9_41.dll", "D3DXSaveSurfaceToFileInMemory"},
      {"nvapi.dll", "nvapi_QueryInterface"},
      {"gdiplus.dll", "GdipCreateBitmapFromStream"},
      {"gdiplus.dll", "GdipCreateBitmapFromFile"},
      {"gdiplus.dll", "GdipCreateBitmapFromHBITMAP"},
      {"gdiplus.dll", "GdipCreateHICONFromBitmap"},
      {"gdiplus.dll", "GdipGetImagePaletteSize"},
      {"gdiplus.dll", "GdipGetImagePalette"},
      {"gdiplus.dll", "GdipGetImagePixelFormat"},
      {"gdiplus.dll", "GdipGetImageGraphicsContext"},
      {"UxTheme.dll", "#47"},
      {"UxTheme.dll", "DrawThemeTextEx"},
      {"UxTheme.dll", "GetThemeSysFont"},
      {"UxTheme.dll", "SetWindowThemeAttribute"},
      {"UxTheme.dll", "GetThemeBackgroundRegion"},
      {"UxTheme.dll", "GetThemeEnumValue"},
      {"UxTheme.dll", "GetThemePropertyOrigin"},
      {"UxTheme.dll", "GetThemeTransitionDuration"},
      {"UxTheme.dll", "GetWindowTheme"},
      {"UxTheme.dll", "DrawThemeParentBackground"},
      {"UxTheme.dll", "GetThemeBackgroundContentRect"},
      {"COMCTL32.dll", "#344"},
      {"COMCTL32.dll", "#345"},
      {"ADVAPI32.dll", "AddConditionalAce"},
      {"tbs.dll", "Tbsip_Submit_Command"},
      {"bthprops.cpl", "BluetoothFindFirstRadio"},
      {"bthprops.cpl", "BluetoothSdpGetAttributeValue"},
      {"UxTheme.dll", "#95"},
      {"UxTheme.dll", "#96"},
      {"UxTheme.dll", "#98"},
      {"UxTheme.dll", "#104"},
      {"UxTheme.dll", "#132"},
      {"UxTheme.dll", "#135"},
      {"UxTheme.dll", "#136"},
      {"BluetoothApis.dll", "BluetoothGATTGetServices"},
      {"BluetoothApis.dll", "BluetoothGATTGetCharacteristics"},
      {"BluetoothApis.dll", "BluetoothGATTGetDescriptors"},
      {"BluetoothApis.dll", "BluetoothGATTGetCharacteristicValue"},
      {"BluetoothApis.dll", "BluetoothGATTSetCharacteristicValue"},
      {"BluetoothApis.dll", "BluetoothGATTSetDescriptorValue"},
      {"BluetoothApis.dll", "BluetoothGATTRegisterEvent"},
      {"BluetoothApis.dll", "BluetoothGATTUnregisterEvent"},
      {"NDFAPI.DLL", "NdfCloseIncident"},
      {"NDFAPI.DLL", "NdfCreateWebIncident"},
      {"NDFAPI.DLL", "NdfExecuteDiagnosis"},
      {"wintab32.dll", "WTInfoA"},
      {"wintab32.dll", "WTOpenA"},
      {"wintab32.dll", "WTClose"},
      {"wintab32.dll", "WTDataGet"},
      {"wintab32.dll", "WTMgrOpen"},
      {"IMM32.dll", "ImmDisableTextFrameService"},
      {"d3dx10_43.dll", "D3DXMatrixTranslation"},
      {"d3dx10_43.dll", "D3DXMatrixScaling"},
      {"d3dx10_43.dll", "D3DXMatrixMultiply"},
      {"d3dx10_43.dll", "D3DXMatrixOrthoOffCenterLH"},
      {"d3dx10_43.dll", "D3DX10CreateFontW"},
      {"d3dx9_43.dll", "D3DXCreateTextureFromFileInMemoryEx"},
      {"d3dx9_43.dll", "D3DXCreateTextureFromFileW"},
      {"d3dx9_43.dll", "D3DXCreateTextureFromFileExW"},
      // Monaco (host_fault 0xc0000005 tiramisu.exe+0x48bd31, 0.2.41.0):
      // the last 4 d3dx9_43 + 7 MSVCR100 static imports.
      {"d3dx9_43.dll", "D3DXCreateTextureFromFileExA"},
      {"d3dx9_43.dll", "D3DXSaveTextureToFileInMemory"},
      {"d3dx9_43.dll", "D3DXSaveTextureToFileW"},
      {"d3dx9_43.dll", "D3DXCreateEffect"},
      {"msvcr100.dll", "fseek"},
      {"msvcr100.dll", "fclose"},
      {"msvcr100.dll", "fopen"},
      {"msvcr100.dll", "_close"},
      {"msvcr100.dll", "qsort"},
      {"msvcr100.dll", "_crt_debugger_hook"},
      {"msvcr100.dll", "_except_handler4_common"},
      {"d3dx9_43.dll", "D3DXCreateTextureFromResourceExW"},
      {"d3dx9_43.dll", "D3DXCreateCubeTexture"},
      {"d3dx9_43.dll", "D3DXCreateCubeTextureFromFileInMemoryEx"},
      {"d3dx9_43.dll", "D3DXCreateVolumeTexture"},
      {"d3dx9_43.dll", "D3DXCreateVolumeTextureFromFileInMemoryEx"},
      {"d3dx9_43.dll", "D3DXFilterTexture"},
      {"d3dx9_43.dll", "D3DXLoadSurfaceFromSurface"},
      {"d3dx9_43.dll", "D3DXSaveTextureToFileA"},
      {"d3dx9_43.dll", "D3DXSaveSurfaceToFileA"},
      {"d3dx9_43.dll", "D3DXGetShaderConstantTable"},
      {"d3dx9_43.dll", "D3DXCreateFontW"},
      {"d3dx9_42.dll", "D3DXCreateFontA"},
      {"gdiplus.dll", "GdipGetGenericFontFamilySansSerif"},
      {"gdiplus.dll", "GdipStringFormatGetGenericTypographic"},
      {"gdiplus.dll", "GdipSetStringFormatLineAlign"},
      {"gdiplus.dll", "GdipCreateHBITMAPFromBitmap"},
      // The Cuphead launcher set (its 0.2.30.0 guest faults carried
      // these 11 missing imports).
      {"gdiplus.dll", "GdipSaveGraphics"},
      {"gdiplus.dll", "GdipRestoreGraphics"},
      {"gdiplus.dll", "GdipSetClipRectI"},
      {"gdiplus.dll", "GdipCreateHalftonePalette"},
      {"gdiplus.dll", "GdipImageRotateFlip"},
      {"gdiplus.dll", "GdipGetSmoothingMode"},
      {"gdiplus.dll", "GdipRotateWorldTransform"},
      {"gdiplus.dll", "GdipTranslateWorldTransform"},
      {"gdiplus.dll", "GdipCreateLineBrushFromRectWithAngleI"},
      {"gdiplus.dll", "GdipCreateFontFromDC"},
      {"gdiplus.dll", "GdipCreateFontFromLogfontA"},
      {"msi.dll", "#8"}, {"msi.dll", "#16"}, {"msi.dll", "#17"},
      {"msi.dll", "#20"}, {"msi.dll", "#32"}, {"msi.dll", "#37"},
      {"msi.dll", "#72"}, {"msi.dll", "#78"}, {"msi.dll", "#84"},
      {"msi.dll", "#88"}, {"msi.dll", "#90"}, {"msi.dll", "#92"},
      {"msi.dll", "#96"}, {"msi.dll", "#113"}, {"msi.dll", "#121"},
      {"msi.dll", "#125"}, {"msi.dll", "#137"}, {"msi.dll", "#141"},
      {"msi.dll", "#151"}, {"msi.dll", "#153"}, {"msi.dll", "#159"},
      {"msi.dll", "#173"}, {"msi.dll", "#205"},
      {"dsetup.dll", "DirectXSetupGetVersion"},
      {"comctl32.dll", "ImageList_GetIconSize"},
      {"dinput.dll", "DirectInputCreateA"},
      {"vcruntime140.dll", "__telemetry_main_invoke_trigger"},
      {"vcruntime140.dll", "__telemetry_main_return_trigger"},
      {"vcruntime140.dll", "__DestructExceptionObject"},
      {"USER32.dll", "IsWindowArranged"},
      {"USER32.dll", "ChangeWindowMessageFilter"},
      {"USER32.dll", "GetPointerFrameTouchInfoHistory"},
      {"USER32.dll", "SkipPointerFrameMessages"},
      {"USER32.dll", "UpdateLayeredWindowIndirect"},
      {"USER32.dll", "LoadCursorFromFileA"},
      {"USER32.dll", "DdeInitializeW"},
      {"USER32.dll", "DdeCreateDataHandle"},
      {"DSOUND.dll", "#1"},
      {"DSOUND.dll", "#9"},
      {"DSOUND.dll", "#10"},
      {"WINMM.dll", "PlaySoundA"},
      {"WINMM.dll", "mciSendStringA"},
      {"WINMM.dll", "mciGetErrorStringA"},
      {"WINMM.dll", "mciGetErrorStringW"},
      {"SHLWAPI.dll", "StrFormatKBSizeA"},
      {"WINSPOOL.DRV", "GetJobA"},
      {"IMM32.dll", "ImmIsUIMessageA"},
      {"MFPlay.DLL", "MFPCreateMediaPlayer"},
      {"steam_api64.dll", "SteamInternal_GameServer_Init_V2"},
      {"steam_api64.dll", "SteamGameServer_GetIPCCallCount"},
      {"libcef.dll", "cef_execute_process"},
      {"libcef.dll", "cef_string_utf8_to_utf16"},
      {"xaudio2_9.dll", "CreateAudioReverb"},
      {"opengl32.dll", "glColor3b"},
      {"opengl32.dll", "glColor3bv"},
      {"opengl32.dll", "glColor3d"},
      {"opengl32.dll", "glColor3dv"},
      {"opengl32.dll", "glColor3i"},
      {"opengl32.dll", "glColor3iv"},
      {"opengl32.dll", "glColor3s"},
      {"opengl32.dll", "glColor3sv"},
      {"opengl32.dll", "glColor3ubv"},
      {"opengl32.dll", "glColor3ui"},
      {"opengl32.dll", "glColor3uiv"},
      {"opengl32.dll", "glColor3us"},
      {"opengl32.dll", "glColor3usv"},
      {"opengl32.dll", "glColor4b"},
      {"opengl32.dll", "glColor4bv"},
      {"opengl32.dll", "glColor4d"},
      {"opengl32.dll", "glColor4dv"},
      {"opengl32.dll", "glColor4i"},
      {"opengl32.dll", "glColor4iv"},
      {"opengl32.dll", "glColor4s"},
      {"opengl32.dll", "glColor4sv"},
      {"opengl32.dll", "glColor4ui"},
      {"opengl32.dll", "glColor4uiv"},
      {"opengl32.dll", "glColor4us"},
      {"opengl32.dll", "glColor4usv"},
      {"opengl32.dll", "glNormal3b"},
      {"opengl32.dll", "glNormal3bv"},
      {"opengl32.dll", "glNormal3d"},
      {"opengl32.dll", "glNormal3dv"},
      {"opengl32.dll", "glNormal3i"},
      {"opengl32.dll", "glNormal3iv"},
      {"opengl32.dll", "glNormal3s"},
      {"opengl32.dll", "glNormal3sv"},
      {"opengl32.dll", "glIndexd"},
      {"opengl32.dll", "glIndexdv"},
      {"opengl32.dll", "glIndexf"},
      {"opengl32.dll", "glIndexfv"},
      {"opengl32.dll", "glIndexi"},
      {"opengl32.dll", "glIndexiv"},
      {"opengl32.dll", "glIndexs"},
      {"opengl32.dll", "glIndexsv"},
      {"opengl32.dll", "glEdgeFlag"},
      {"opengl32.dll", "glEdgeFlagv"},
      {"opengl32.dll", "glRasterPos2d"},
      {"opengl32.dll", "glRasterPos2dv"},
      {"opengl32.dll", "glRasterPos2f"},
      {"opengl32.dll", "glRasterPos2fv"},
      {"opengl32.dll", "glRasterPos2i"},
      {"opengl32.dll", "glRasterPos2iv"},
      {"opengl32.dll", "glRasterPos2s"},
      {"opengl32.dll", "glRasterPos2sv"},
      {"opengl32.dll", "glRasterPos3d"},
      {"opengl32.dll", "glRasterPos3dv"},
      {"opengl32.dll", "glRasterPos3f"},
      {"opengl32.dll", "glRasterPos3fv"},
      {"opengl32.dll", "glRasterPos3i"},
      {"opengl32.dll", "glRasterPos3iv"},
      {"opengl32.dll", "glRasterPos3s"},
      {"opengl32.dll", "glRasterPos3sv"},
      {"opengl32.dll", "glRasterPos4d"},
      {"opengl32.dll", "glRasterPos4dv"},
      {"opengl32.dll", "glRasterPos4f"},
      {"opengl32.dll", "glRasterPos4fv"},
      {"opengl32.dll", "glRasterPos4i"},
      {"opengl32.dll", "glRasterPos4iv"},
      {"opengl32.dll", "glRasterPos4s"},
      {"opengl32.dll", "glRasterPos4sv"},
      {"opengl32.dll", "glBitmap"},
      {"opengl32.dll", "glLogicOp"},
      {"opengl32.dll", "glFogCoordf"},
      {"opengl32.dll", "glFogCoordfv"},
      {"opengl32.dll", "glFogCoordd"},
      {"opengl32.dll", "glFogCoorddv"},
      {"opengl32.dll", "glPointParameterf"},
      {"opengl32.dll", "glPointParameterfv"},
      {"opengl32.dll", "glPointParameteri"},
      {"opengl32.dll", "glPointParameteriv"},
      {"opengl32.dll", "glLoadTransposeMatrixf"},
      {"opengl32.dll", "glLoadTransposeMatrixd"},
      {"opengl32.dll", "glMultTransposeMatrixf"},
      {"opengl32.dll", "glMultTransposeMatrixd"},
      {"opengl32.dll", "glMultiTexCoord4f"},
      {"opengl32.dll", "glMultiTexCoord4fv"},
      {"opengl32.dll", "glMultiTexCoord4d"},
      {"opengl32.dll", "glMultiTexCoord4dv"},
      {"opengl32.dll", "glMultiTexCoord4i"},
      {"opengl32.dll", "glMultiTexCoord4iv"},
      {"opengl32.dll", "glMultiTexCoord4s"},
      {"opengl32.dll", "glMultiTexCoord4sv"},
      {"opengl32.dll", "glGetTexParameterfv"},
      {"opengl32.dll", "glGetTexLevelParameterfv"},
      {"opengl32.dll", "glAreTexturesResident"},
      {"opengl32.dll", "glPrioritizeTextures"},
      // run-opengl32 (OpenGL gap closure): 43 new entry points +
      // 31 registered-but-unlisted ABI entries.
      {"opengl32.dll", "glColorMaterial"},
      {"opengl32.dll", "glGetTexParameteriv"},
      {"opengl32.dll", "glLightModelf"},
      {"opengl32.dll", "glLightModeli"},
      {"opengl32.dll", "glLightf"},
      {"opengl32.dll", "glMaterialf"},
      {"opengl32.dll", "glTexEnvfv"},
      {"opengl32.dll", "glTexGenfv"},
      {"opengl32.dll", "glTexGeni"},
      {"opengl32.dll", "wglSwapBuffers"},
      {"opengl32.dll", "wglCreateContext"},
      {"opengl32.dll", "wglDeleteContext"},
      {"opengl32.dll", "wglGetProcAddress"},
      {"opengl32.dll", "wglMakeCurrent"},
      {"opengl32.dll", "glBeginQueryARB"},
      {"opengl32.dll", "glDebugMessageCallbackARB"},
      {"opengl32.dll", "glDeleteObjectARB"},
      {"opengl32.dll", "glDeleteQueriesARB"},
      {"opengl32.dll", "glEndQueryARB"},
      {"opengl32.dll", "glGenQueriesARB"},
      {"opengl32.dll", "glGetFramebufferAttachmentParameteriv"},
      {"opengl32.dll", "glGetFramebufferAttachmentParameterivEXT"},
      {"opengl32.dll", "glGetInfoLogARB"},
      {"opengl32.dll", "glGetObjectParameterivARB"},
      {"opengl32.dll", "glGetQueryObjecti64v"},
      {"opengl32.dll", "glGetQueryObjecti64vARB"},
      {"opengl32.dll", "glGetQueryObjectivARB"},
      {"opengl32.dll", "glGetQueryObjectui64v"},
      {"opengl32.dll", "glGetQueryObjectui64vARB"},
      {"opengl32.dll", "glGetQueryObjectui64vEXT"},
      {"opengl32.dll", "glGetQueryObjectuivARB"},
      {"opengl32.dll", "glRectd"},
      {"opengl32.dll", "glRectdv"},
      {"opengl32.dll", "glRectf"},
      {"opengl32.dll", "glRectfv"},
      {"opengl32.dll", "glRecti"},
      {"opengl32.dll", "glRectiv"},
      {"opengl32.dll", "glRects"},
      {"opengl32.dll", "glRectsv"},
      {"opengl32.dll", "glTexCoord1d"},
      {"opengl32.dll", "glTexCoord1dv"},
      {"opengl32.dll", "glTexCoord1f"},
      {"opengl32.dll", "glTexCoord1fv"},
      {"opengl32.dll", "glTexCoord1i"},
      {"opengl32.dll", "glTexCoord1iv"},
      {"opengl32.dll", "glTexCoord1s"},
      {"opengl32.dll", "glTexCoord1sv"},
      {"opengl32.dll", "glTexCoord2dv"},
      {"opengl32.dll", "glTexCoord2i"},
      {"opengl32.dll", "glTexCoord2iv"},
      {"opengl32.dll", "glTexCoord2s"},
      {"opengl32.dll", "glTexCoord2sv"},
      {"opengl32.dll", "glTexCoord3d"},
      {"opengl32.dll", "glTexCoord3dv"},
      {"opengl32.dll", "glTexCoord3f"},
      {"opengl32.dll", "glTexCoord3fv"},
      {"opengl32.dll", "glTexCoord3i"},
      {"opengl32.dll", "glTexCoord3iv"},
      {"opengl32.dll", "glTexCoord3s"},
      {"opengl32.dll", "glTexCoord3sv"},
      {"opengl32.dll", "glTexSubImage1D"},
      {"opengl32.dll", "glVertexAttrib2sv"},
      {"opengl32.dll", "glVertexAttrib3d"},
      {"opengl32.dll", "glVertexAttrib3dv"},
      {"opengl32.dll", "glVertexAttrib3fv"},
      {"opengl32.dll", "glVertexAttrib3s"},
      {"opengl32.dll", "glVertexAttrib3sv"},
      {"opengl32.dll", "glVertexAttrib4Nbv"},
      {"opengl32.dll", "glVertexAttrib4Niv"},
      {"opengl32.dll", "glVertexAttrib4Nsv"},
      {"opengl32.dll", "glVertexAttrib4Nub"},
      {"opengl32.dll", "glQueryCounter"},
      {"opengl32.dll", "glGetQueryiv"},
      {"opengl32.dll", "glIsQuery"},
      // run62 (Borderlands 2, host_fault 0xc0000005 tiramisu.exe+0x4dc811,
      // 0.2.51.0): the 25 static imports the host faulted resolving.
      {"msvcr100.dll", "_vsnprintf_s"},
      {"msvcr100.dll", "_CIsqrt"},
      {"msvcr100.dll", "_CIsin"},
      {"msvcr100.dll", "_CIpow"},
      {"msvcr100.dll", "floor"},
      {"msvcr100.dll", "feof"},
      {"msvcr100.dll", "fwrite"},
      {"msvcr100.dll", "ftell"},
      {"msvcr100.dll", "ferror"},
      {"msvcr100.dll", "clearerr"},
      {"msvcr100.dll", "fopen_s"},
      {"msvcr100.dll", "strncpy_s"},
      {"msvcr100.dll", "strcpy_s"},
      {"msvcr100.dll", "??0exception@std@@QAE@ABQBD@Z"},
      {"msvcr100.dll", "??0exception@std@@QAE@ABV01@@Z"},
      {"msvcr100.dll", "??1exception@std@@UAE@XZ"},
      {"msvcr100.dll", "?what@exception@std@@UBEPBDXZ"},
      {"msvcr100.dll", "?_type_info_dtor_internal_method@type_info@@QAEXXZ"},
      {"msvcr100.dll", "_CxxThrowException"},
      {"msvcr100.dll", "__CxxFrameHandler3"},
      {"d3dx9_43.dll", "D3DXCheckVersion"},
      {"d3dx9_43.dll", "D3DXDebugMute"},
      {"d3dx9_43.dll", "D3DXPreprocessShader"},
      {"d3dx9_43.dll", "D3DXVec2TransformCoord"},
      {"steam_api.dll", "SteamGameServer"},
      // run62 (Nidhogg, guest_fault 0xc0000005, 0.2.51.0): the 46
      // Steamworks_x64.dll flat exports + the 2 rpcrt4.dll UUID exports.
      {"Steamworks_x64.dll", "steam_user_owns_dlc"},
      {"Steamworks_x64.dll", "_steam_user_owns_dlc@8"},
      {"Steamworks_x64.dll", "steam_user_installed_dlc"},
      {"Steamworks_x64.dll", "_steam_user_installed_dlc@8"},
      {"Steamworks_x64.dll", "steam_current_game_language"},
      {"Steamworks_x64.dll", "_steam_current_game_language@0"},
      {"Steamworks_x64.dll", "steam_available_languages"},
      {"Steamworks_x64.dll", "_steam_available_languages@0"},
      {"Steamworks_x64.dll", "steam_activate_overlay"},
      {"Steamworks_x64.dll", "_steam_activate_overlay@8"},
      {"Steamworks_x64.dll", "steam_activate_overlay_browser"},
      {"Steamworks_x64.dll", "_steam_activate_overlay_browser@4"},
      {"Steamworks_x64.dll", "steam_activate_overlay_user"},
      {"Steamworks_x64.dll", "_steam_activate_overlay_user@12"},
      {"Steamworks_x64.dll", "steam_activate_overlay_store"},
      {"Steamworks_x64.dll", "_steam_activate_overlay_store@8"},
      {"Steamworks_x64.dll", "steam_get_persona_name"},
      {"Steamworks_x64.dll", "_steam_get_persona_name@0"},
      {"Steamworks_x64.dll", "steam_get_user_persona_name"},
      {"Steamworks_x64.dll", "_steam_get_user_persona_name@8"},
      {"Steamworks_x64.dll", "steam_is_overlay_enabled"},
      {"Steamworks_x64.dll", "_steam_is_overlay_enabled@0"},
      {"Steamworks_x64.dll", "steam_is_overlay_activated"},
      {"Steamworks_x64.dll", "_steam_is_overlay_activated@0"},
      {"Steamworks_x64.dll", "steam_is_cloud_enabled_for_app"},
      {"Steamworks_x64.dll", "_steam_is_cloud_enabled_for_app@0"},
      {"Steamworks_x64.dll", "steam_is_cloud_enabled_for_account"},
      {"Steamworks_x64.dll", "_steam_is_cloud_enabled_for_account@0"},
      {"Steamworks_x64.dll", "steam_file_persisted"},
      {"Steamworks_x64.dll", "_steam_file_persisted@4"},
      {"Steamworks_x64.dll", "steam_get_quota_total"},
      {"Steamworks_x64.dll", "_steam_get_quota_total@0"},
      {"Steamworks_x64.dll", "steam_get_quota_free"},
      {"Steamworks_x64.dll", "_steam_get_quota_free@0"},
      {"Steamworks_x64.dll", "steam_file_write"},
      {"Steamworks_x64.dll", "_steam_file_write@16"},
      {"Steamworks_x64.dll", "steam_file_write_file"},
      {"Steamworks_x64.dll", "_steam_file_write_file@8"},
      {"Steamworks_x64.dll", "steam_file_read"},
      {"Steamworks_x64.dll", "_steam_file_read@4"},
      {"Steamworks_x64.dll", "steam_file_delete"},
      {"Steamworks_x64.dll", "_steam_file_delete@4"},
      {"Steamworks_x64.dll", "steam_file_exists"},
      {"Steamworks_x64.dll", "_steam_file_exists@4"},
      {"Steamworks_x64.dll", "steam_file_size"},
      {"Steamworks_x64.dll", "_steam_file_size@4"},
      {"rpcrt4.dll", "UuidCreate"},
      {"rpcrt4.dll", "UuidToStringW"},
      // run63 (Pikuniku Unity self-exit + Geometry Dash msvcp140 gaps): the
      // flat ISteamClient UnifiedMessages accessor + the 4 remaining GD
      // 64-bit iostream symbols in k_msvcp140_fns.
      {"steam_api64.dll", "SteamAPI_ISteamClient_GetISteamUnifiedMessages"},
      {"msvcp140.dll", "??Bios_base@std@@QEBA_NXZ"},
      {"msvcp140.dll", "?snextc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ"},
      {"msvcp140.dll", "?_Ipfx@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA_N_N@Z"},
      {"msvcp140.dll", "?_Init@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXPEAPEAD0PEAH001@Z"},
  };
  for (const auto& ms : k_must_resolve) {
    char lbl[128];
    snprintf(lbl, sizeof(lbl), "resolve %s!%s", ms.mod, ms.sym);
    check(trt_resolve_module(nullptr, ms.mod, ms.sym, 0) != nullptr, lbl);
  }

  // Wine's x3daudio1_4..7 and xaudio2_8..9 specs declare these
  // factories and helpers cdecl on PE32. The caller reclaims every slot.
  for (const char* module : {"x3daudio1_4", "x3daudio1_5", "x3daudio1_6",
                             "x3daudio1_7", "xaudio2_8", "xaudio2_9"}) {
    check(x86_is_cdecl(module, "X3DAudioInitialize") &&
          trt_abi_arg_count(module, "X3DAudioInitialize") == 3,
          "PE32 X3DAudioInitialize leaves three slots for the caller");
    check(x86_is_cdecl(module, "X3DAudioCalculate") &&
          trt_abi_arg_count(module, "X3DAudioCalculate") == 5,
          "PE32 X3DAudioCalculate leaves five slots for the caller");
    if (strncmp(module, "xaudio2", 7) == 0) {
      check(x86_is_cdecl(module, "CreateFX") && trt_abi_arg_count(module, "CreateFX") == 4,
            "PE32 CreateFX leaves four slots for the caller");
    }
  }

  // MCI messages use the numeric IDs in mmsystem.h. A single-character
  // output is a terminator with zero copied characters (FALSE).
  {
    auto ansi = resolve_fn<u32(TRT_GUEST_ABI*)(u32, char*, u32)>("winmm", "mciGetErrorStringA");
    auto wide = resolve_fn<u32(TRT_GUEST_ABI*)(u32, u16*, u32)>("winmm", "mciGetErrorStringW");
    if (ansi && wide) {
      char text[64]{};
      u16 output[5]{0,0,0,0,0xfafa};
      check(ansi(346, text, sizeof(text)) && !strcmp(text, "There is no display window."),
            "MCI maps MCIERR_NO_WINDOW to its WinMM resource");
      check(wide(349, output, 4) && output[0]=='C' && output[1]=='a' && output[2]=='n' &&
            !output[3] && output[4]==0xfafa, "MCI wide truncation counts UTF-16 units");
      text[0]='x'; text[1]='!';
      check(!ansi(261, text, 1) && !text[0] && text[1]=='!', "MCI reports no ANSI text for size one");
      output[0]='x'; output[1]='!';
      check(!wide(261, output, 1) && !output[0] && output[1]=='!', "MCI reports no wide text for size one");
      check(ansi(336, text, sizeof(text)) && strstr(text, "song pointer"), "MCI sequencer error has correct ID");
      check(!wide(9999, output, 2) && !ansi(261, nullptr, 50), "MCI invalid arguments return false");
    }
  }

  {
    x86_context ctx{};
    x86_cpu_init(&ctx);
    check(x86_mem_commit(&ctx, 0x10000, 0x10000) == 0, "PE32 chrono test stack");
    ctx.regs.esp = 0x1f000;
    auto qpc = resolve_fn<int(TRT_STDCALL*)(i64*)>("kernel32", "QueryPerformanceCounter");
    auto qpf = resolve_fn<int(TRT_STDCALL*)(i64*)>("kernel32", "QueryPerformanceFrequency");
    for (const char* symbol : {"_Query_perf_counter", "_Query_perf_frequency"}) {
      const bool frequency = !strcmp(symbol, "_Query_perf_frequency");
      auto query = frequency ? qpf : qpc;
      if (!query) { check(false, "kernel32 performance clock resolves"); continue; }
      i64 before = 0, after = 0;
      query(&before);
      ctx.regs.edx = 0xabababab;
      int nargs, cdecl;
      u32 lo = x86_dispatch_import(&ctx, -1, "msvcp140.dll", symbol, &nargs, &cdecl);
      i64 result = i64((u64(ctx.regs.edx) << 32) | lo);
      query(&after);
      check(before <= result && result <= after && before > 0, "PE32 chrono returns kernel clock in EDX:EAX");
      check(cdecl && nargs == 0, "PE32 chrono preserves zero-argument cdecl ABI");
    }
    x86_cpu_reset(&ctx);
  }
  // Regression: Undertale probes WINMM!mciGetErrorStringA at startup.
  auto fn_mci_err = resolve_fn<u32(TRT_GUEST_ABI*)(u32, char*, u32)>("WINMM.dll", "mciGetErrorStringA");
  check(fn_mci_err != nullptr, "mciGetErrorStringA resolves");
  if (fn_mci_err) {
    char ebuf[64] = {0};
    check(fn_mci_err(261, ebuf, sizeof(ebuf)) == 1 && ebuf[0] != 0,
          "mciGetErrorStringA(261) returns text");
    check(fn_mci_err(9999, ebuf, sizeof(ebuf)) == 0,
          "mciGetErrorStringA(unknown) returns FALSE");
  }

  // Functional round-trips: DDE, D3DXMatrixStack, D3DX RH projection, GDI+ HICON/palette
  auto dde_init = resolve_fn<u32(TRT_GUEST_ABI*)(u32*, void*, u32, u32)>("USER32.dll", "DdeInitializeW");
  auto dde_uninit = resolve_fn<int(TRT_GUEST_ABI*)(u32)>("USER32.dll", "DdeUninitialize");
  auto dde_str = resolve_fn<void*(TRT_GUEST_ABI*)(u32, const u16*, int)>("USER32.dll", "DdeCreateStringHandleW");
  auto dde_q = resolve_fn<u32(TRT_GUEST_ABI*)(u32, void*, u16*, u32, int)>("USER32.dll", "DdeQueryStringW");
  u32 inst = 0;
  check(dde_init && dde_uninit && dde_str && dde_q, "DDE procs resolved");
  if (dde_init && dde_uninit && dde_str && dde_q) {
    check(dde_init(&inst, nullptr, 0, 0) == 0 && inst != 0, "DdeInitializeW");
    const u16 topic[] = {'T','R','T',0};
    void* hsz = dde_str(inst, topic, 1200);
    u16 qbuf[16] = {0};
    check(hsz != nullptr && dde_q(inst, hsz, qbuf, 16, 1200) == 3 && qbuf[0] == 'T',
          "DdeCreateStringHandleW/DdeQueryStringW round-trip");
    check(dde_uninit(inst) == 1, "DdeUninitialize");
  }

  auto fn_ms = resolve_fn<int(TRT_GUEST_ABI*)(u32, void**)>("d3dx9_42.dll", "D3DXCreateMatrixStack");
  void* stack = nullptr;
  check(fn_ms && fn_ms(0, &stack) == 0 && stack != nullptr, "D3DXCreateMatrixStack");
  if (stack) {
    void** vt = *(void***)stack;
    auto push = reinterpret_cast<i32(TRT_GUEST_ABI*)(void*)>(vt[4]);
    auto pop = reinterpret_cast<i32(TRT_GUEST_ABI*)(void*)>(vt[3]);
    auto xlate = reinterpret_cast<i32(TRT_GUEST_ABI*)(void*, float, float, float)>(vt[15]);
    auto get_top = reinterpret_cast<float*(TRT_GUEST_ABI*)(void*)>(vt[17]);
    auto rel = reinterpret_cast<u32(TRT_GUEST_ABI*)(void*)>(vt[2]);
    push(stack);
    xlate(stack, 5.f, 6.f, 7.f);
    float* m = get_top(stack);
    check(std::fabs(m[12] - 5.f) < 1e-4 && std::fabs(m[13] - 6.f) < 1e-4, "MatrixStack Translate");
    pop(stack);
    check(std::fabs(get_top(stack)[12]) < 1e-4, "MatrixStack Pop restores identity");
    check(rel(stack) == 0, "MatrixStack Release");
  }
}


static int g_init_calls;

static void TRT_GUEST_ABI count_initializer() { ++g_init_calls; }
static i32 TRT_GUEST_ABI fail_initializer() { ++g_init_calls; return 7; }

static void test_legacy_crt_and_dwm() {
  const char* crt = "MSVCR100.dll";
  auto alloc = resolve_fn<void*(TRT_GUEST_ABI*)(u64)>(crt, "malloc");
  auto release = resolve_fn<void(TRT_GUEST_ABI*)(void*)>(crt, "free");
  auto copy = resolve_fn<char*(TRT_GUEST_ABI*)(char*, const char*, u64)>(crt, "strncpy");
  auto find = resolve_fn<char*(TRT_GUEST_ABI*)(const char*, i32)>(crt, "strchr");
  auto pid = resolve_fn<i32(TRT_GUEST_ABI*)()>(crt, "_getpid");
  auto init = resolve_fn<void(TRT_GUEST_ABI*)(void**, void**)>(crt, "_initterm");
  auto init_e = resolve_fn<i32(TRT_GUEST_ABI*)(void**, void**)>(crt, "_initterm_e");
  auto format = resolve_fn<i32(TRT_GUEST_ABI*)(char*, u64, const char*, const u64*)>(crt, "_vsnprintf");
  check(alloc && release && copy && find && pid && init && init_e && format,
        "VC10 reached startup imports have implementations");
  if (alloc && release && copy && find && pid && init && init_e && format) {
    auto* memory = static_cast<char*>(alloc(8));
    check(memory && copy(memory, "abc", 8) == memory &&
          find(memory, 'b') == memory + 1 && memory[7] == 0,
          "VC10 allocator and string functions preserve pointers and padding");
    release(memory);
    check(pid() > 0, "VC10 guest PID");
    void* constructors[] = {nullptr, reinterpret_cast<void*>(&count_initializer)};
    init(constructors, constructors + 2);
    void* checks[] = {reinterpret_cast<void*>(&fail_initializer),
                      reinterpret_cast<void*>(&fail_initializer)};
    check(init_e(checks, checks + 2) == 7 && g_init_calls == 2,
          "VC10 walks constructors and stops at the first failing initializer");
    const u64 va[] = {42};
    char output[4] = {'?', '?', '?', '?'};
    check(format(output, 2, "%d", va) == 2 && memcmp(output, "42??", 4) == 0,
          "legacy _vsnprintf does not terminate an exact-fit output");
    check(format(output, 1, "%d", va) == -1 && output[0] == '4',
          "legacy _vsnprintf writes count characters on truncation");
    char padded[145] = {};
    check(format(padded, sizeof(padded), "%144d", va) == 144 &&
          padded[0] == ' ' && memcmp(padded + 142, "42", 3) == 0,
          "VC10 honors numeric width past the formatter scratch buffer");
  }
  check(!trt_resolve_export(crt, "UnknownVc10Export", 0) &&
        !trt_symbol_class(crt, "UnknownVc10Export", nullptr),
        "unknown VC10 exports stay unresolved");
  auto dwm = resolve_fn<i32(TRT_GUEST_ABI*)(i32)>("dwmapi.dll", "DwmEnableMMCSS");
  check(dwm && (u32)dwm(1) == 0x80004001u && (u32)dwm(0) == 0x80004001u,
        "DwmEnableMMCSS returns unsupported for both request values");
  check(trt_abi_arg_count("dwmapi.dll", "DwmEnableMMCSS") == 1,
        "DwmEnableMMCSS PE32 ABI");
}

static void test_vc10_math_and_dde_lifetime() {
  const char* crt = "msvcr100.dll";
  auto split = resolve_fn<double(TRT_GUEST_ABI*)(double, i32*)>(crt, "frexp");
  auto log10 = resolve_fn<float(TRT_GUEST_ABI*)(float)>(crt, "log10f");
  auto parse = resolve_fn<u32(TRT_GUEST_ABI*)(const char*, char**, i32)>(crt, "strtoul");
  auto crt_errno = resolve_fn<i32*(TRT_GUEST_ABI*)()>(crt, "_errno");
  i32 exp = 0;
  check(split && split(-12.0, &exp) == -0.75 && exp == 4 && log10 &&
        std::fabs(log10(1000.0f) - 3.0f) < 0.0001f, "VC10 math returns Win64 floating results and exponent");
  if (parse && crt_errno) {
    char* end = nullptr;
    *crt_errno() = 0;
    bool overflow = parse("4294967296abc", &end, 10) == UINT32_MAX && end &&
                    *end == 'a' && *crt_errno() == ERANGE;
    *crt_errno() = 0;
    check(overflow && parse("-2", nullptr, 10) == UINT32_MAX - 1 &&
          *crt_errno() == 0, "VC10 strtoul is LLP64 and reports overflow");
  } else {
    check(false, "VC10 integer conversion and errno resolve");
  }

  const char* user = "user32.dll";
  auto init = resolve_fn<u32(TRT_GUEST_ABI*)(u32*, void*, u32, u32)>(user, "DdeInitializeW");
  auto uninit = resolve_fn<int(TRT_GUEST_ABI*)(u32)>(user, "DdeUninitialize");
  auto create = resolve_fn<void*(TRT_GUEST_ABI*)(u32, const u16*, i32)>(user, "DdeCreateStringHandleW");
  auto query = resolve_fn<u32(TRT_GUEST_ABI*)(u32, void*, u16*, u32, i32)>(user, "DdeQueryStringW");
  auto free_str = resolve_fn<int(TRT_GUEST_ABI*)(u32, void*)>(user, "DdeFreeStringHandle");
  auto disconnect = resolve_fn<int(TRT_GUEST_ABI*)(void*)>(user, "DdeDisconnect");
  auto last_error = resolve_fn<u32(TRT_GUEST_ABI*)(u32)>(user, "DdeGetLastError");
  if (!init || !uninit || !create || !query || !free_str || !disconnect || !last_error) {
    check(false, "DDE lifecycle exports resolve");
    return;
  }
  u32 a = 0, b = 0;
  check(init(&a, nullptr, 0, 1) == 0x4006u && a == 0 &&
        init(&a, nullptr, 0, 0) == 0 && init(&b, nullptr, 0, 0) == 0 && a != b,
        "DDE rejects reserved input and creates distinct instances");
  const u16 text[] = {'t','o','p','i','c',0};
  void* item = create(a, text, 1200);
  check(item && free_str(b, item) == 0 && last_error(b) == 0x4006u &&
        last_error(b) == 0 && query(a, item, nullptr, 0, 1200) == 5,
        "DDE foreign free fails without deleting the owner's string");
  const u32 stale = a;
  check(uninit(a) && init(&a, nullptr, 0, 0) == 0x4006u && a == stale &&
        !disconnect(nullptr) && uninit(b), "DDE rejects retired IDs and invalid conversations");
}

static void test_volume_space() {
  auto shell = resolve_fn<int(TRT_STDCALL*)(const u16*, u64*, u64*, u64*)>(
      "shell32.dll", "SHGetDiskFreeSpaceExW");
  auto kernel = resolve_fn<int(TRT_STDCALL*)(const u16*, u64*, u64*, u64*)>(
      "kernel32.dll", "GetDiskFreeSpaceExW");
  check(shell && shell == kernel, "shell32 forwards disk space to the shared VFS query");
  if (!shell || !kernel) return;
  trt_vfs_mount("Z:", ".");
  trt_vfs_set_cwd("Z:\\");
  struct statvfs host{};
  check(statvfs(".", &host) == 0, "read host filesystem reference");
  u64 free = 0, available = 0, total = 0;
  check(shell(nullptr, &available, &total, &free) == 1 &&
        total == (u64)host.f_blocks * host.f_frsize && available <= free && free <= total,
        "disk space reports statistics on the mounted volume");
  const u16 absent[] = {'Z', ':', '\\', 'n', 'o', '-', 's', 'u', 'c', 'h', '-', 'd', 'i', 'r', 0};
  total = 55;
  check(kernel(absent, nullptr, &total, nullptr) == 0 && total == 55,
        "missing disk-space path fails without writing outputs");
}

static void model_launcher_child(const char* exe, const char* cmdline, int* pid) {
  *pid = strcmp(exe, "launcher-fixture.exe") == 0 &&
         strcmp(cmdline, "launcher-fixture.exe --probe") == 0 ? 7300 : -1;
}

static void test_msi_records() {
  // All 24 telemetry ordinals resolve (Brawlhalla imports msi.dll by
  // ordinal; the UploadedGame record adds #169).
  for (u16 ord : {8, 16, 17, 20, 32, 37, 72, 78, 84, 88, 90, 92, 96, 113,
                  121, 125, 137, 141, 151, 153, 159, 169, 173, 205}) {
    check(trt_resolve_export("msi.dll", nullptr, ord) != nullptr,
          "msi: telemetry ordinal resolves");
  }
  check(trt_resolve_export("msi.dll", "MsiCreateRecord", 0) != nullptr,
        "msi: MsiCreateRecord resolves by name");
  check(trt_resolve_export("msi.dll", "MsiRecordSetStringW", 0) != nullptr,
        "msi: MsiRecordSetStringW resolves by name");
  check(trt_resolve_export("msi.dll", "MsiFormatRecordW", 0) != nullptr,
        "msi: MsiFormatRecordW resolves by name");
  check(trt_resolve_export("msi.dll", "MsiCloseHandle", 0) != nullptr,
        "msi: MsiCloseHandle resolves by name");

  auto create = resolve_fn<u32(TRT_GUEST_ABI*)(u32)>("msi.dll",
                                                     "MsiCreateRecord");
  auto set_int =
      resolve_fn<u32(TRT_GUEST_ABI*)(u32, u32, i32)>("msi.dll",
                                                     "MsiRecordSetInteger");
  auto set_str_w = resolve_fn<u32(TRT_GUEST_ABI*)(u32, u32, const u16*)>(
      "msi.dll", "MsiRecordSetStringW");
  auto set_str_a = resolve_fn<u32(TRT_GUEST_ABI*)(u32, u32, const char*)>(
      "msi.dll", "MsiRecordSetStringA");
  auto get_int =
      resolve_fn<i32(TRT_GUEST_ABI*)(u32, u32)>("msi.dll",
                                                "MsiRecordGetInteger");
  auto get_str_w = resolve_fn<u32(TRT_GUEST_ABI*)(u32, u32, u16*, u32*)>(
      "msi.dll", "MsiRecordGetStringW");
  auto get_count =
      resolve_fn<u32(TRT_GUEST_ABI*)(u32)>("msi.dll",
                                           "MsiRecordGetFieldCount");
  auto clear =
      resolve_fn<u32(TRT_GUEST_ABI*)(u32)>("msi.dll", "MsiRecordClearData");
  auto is_null =
      resolve_fn<i32(TRT_GUEST_ABI*)(u32, u32)>("msi.dll", "MsiRecordIsNull");
  auto data_size =
      resolve_fn<u32(TRT_GUEST_ABI*)(u32, u32)>("msi.dll",
                                                "MsiRecordDataSize");
  auto format_w = resolve_fn<u32(TRT_GUEST_ABI*)(u32, u32, u16*, u32*)>(
      "msi.dll", "MsiFormatRecordW");
  auto close =
      resolve_fn<u32(TRT_GUEST_ABI*)(u32)>("msi.dll", "MsiCloseHandle");
  auto close_all =
      resolve_fn<u32(TRT_GUEST_ABI*)()>("msi.dll", "MsiCloseAllHandles");
  check(create && set_int && set_str_w && set_str_a && get_int && get_str_w &&
            get_count && clear && is_null && data_size && format_w && close &&
            close_all,
        "msi: record entry points resolve");
  if (!create || !set_int || !set_str_w || !set_str_a || !get_int ||
      !get_str_w || !get_count || !clear || !is_null || !data_size ||
      !format_w || !close || !close_all) {
    return;
  }

  // CreateRecord(0) is a live handle; >65535 params fails (Wine).
  const u32 h = create(3);
  check(h != 0, "msi: MsiCreateRecord returns a live handle");
  check(create(65536) == 0, "msi: MsiCreateRecord rejects >65535 params");
  if (!h) return;
  check(get_count(h) == 3, "msi: field count is the param count");
  check(get_count(0) == (u32)-1, "msi: field count of a bad handle is -1");
  check(is_null(h, 1) == 1, "msi: fresh field is null");
  check(data_size(h, 1) == 0, "msi: null field has size 0");

  // Integer round-trip, including the NULL_INTEGER sentinel -> NULL field.
  check(set_int(h, 1, 42) == 0, "msi: set integer succeeds");
  check(get_int(h, 1) == 42, "msi: integer round-trips");
  check(data_size(h, 1) == 4, "msi: integer field size is sizeof(int)");
  check(set_int(h, 1, (i32)0x80000000) == 0,
        "msi: set MSI_NULL_INTEGER succeeds");
  check(is_null(h, 1) == 1, "msi: MSI_NULL_INTEGER makes the field null");
  check(get_int(h, 1) == (i32)0x80000000,
        "msi: null integer field reads as MSI_NULL_INTEGER");
  check(set_int(h, 9, 1) == 87,
        "msi: set integer past the field count is ERROR_INVALID_PARAMETER");
  check(get_int(h, 9) == (i32)0x80000000,
        "msi: get integer past the field count is MSI_NULL_INTEGER");

  // String round-trip (W and A), GetString buffer rules, DataSize.
  const u16 hello[] = {u'H', u'i', 0};
  check(set_str_w(h, 2, hello) == 0, "msi: set wide string succeeds");
  check(is_null(h, 2) == 0, "msi: string field is not null");
  check(data_size(h, 2) == 2, "msi: string field size is the char count");
  check(get_int(h, 2) == (i32)0x80000000,
        "msi: non-numeric string reads as MSI_NULL_INTEGER");
  u16 buf[16] = {};
  u32 cap = 16;
  check(get_str_w(h, 2, buf, &cap) == 0 && cap == 2 && buf[0] == u'H' &&
            buf[1] == u'i' && buf[2] == 0,
        "msi: wide string round-trips with length");
  cap = 2;  // Too small (needs len+1 for the NUL): MORE_DATA + truncated.
  check(get_str_w(h, 2, buf, &cap) == 234 && cap == 2,
        "msi: short buffer is ERROR_MORE_DATA with the length");
  check(set_str_a(h, 2, "Yo") == 0, "msi: set ANSI string succeeds");
  char abuf[16] = {};
  cap = 16;
  auto get_str_a =
      resolve_fn<u32(TRT_GUEST_ABI*)(u32, u32, char*, u32*)>(
          "msi.dll", "MsiRecordGetStringA");
  check(get_str_a && get_str_a(h, 2, abuf, &cap) == 0 && cap == 2 &&
            std::strcmp(abuf, "Yo") == 0,
        "msi: ANSI string round-trips");
  check(set_str_w(h, 2, nullptr) == 0, "msi: set NULL string clears field");
  check(is_null(h, 2) == 1, "msi: NULL string makes the field null");
  check(set_str_w(h, 9, hello) == 1616,
        "msi: set string past the field count is ERROR_INVALID_FIELD");

  // FormatRecord: field 0 is the format, [N] substitutes field N.
  const u16 fmt[] = {u'F', u'i', u'l', u'e', u' ', u'[', u'1', u']', u' ',
                     u'n', u'o', u't', u' ', u'f', u'o', u'u', u'n', u'd', 0};
  const u16 name[] = {u'x', u'.', u'm', u's', u'i', 0};
  check(set_str_w(h, 0, fmt) == 0, "msi: set format string succeeds");
  check(set_str_w(h, 1, name) == 0, "msi: set format field succeeds");
  u16 fbuf[64] = {};
  cap = 64;
  check(format_w(0, h, fbuf, &cap) == 0,
        "msi: FormatRecord succeeds with a null install handle");
  {
    std::u16string got;
    for (u32 i = 0; i < cap; ++i) got += (char16_t)fbuf[i];
    check(got == u"File x.msi not found",
          "msi: FormatRecord substitutes [1]");
  }
  cap = 4;  // Short buffer: MORE_DATA, length reported.
  check(format_w(0, h, fbuf, &cap) == 234 && cap == 20,
        "msi: FormatRecord short buffer is MORE_DATA with the length");
  // No format string in field 0: Wine's default "N: [N] " format.
  check(set_str_w(h, 0, nullptr) == 0, "msi: clear format field");
  check(set_int(h, 1, 7) == 0, "msi: set integer for default format");
  cap = 64;
  check(format_w(0, h, fbuf, &cap) == 0, "msi: default format succeeds");
  {
    std::u16string got;
    for (u32 i = 0; i < cap; ++i) got += (char16_t)fbuf[i];
    check(got == u"1: 7 2:  3:  ",
          "msi: default format lists the fields with values");
  }

  // ClearData + bad-handle behaviour.
  check(clear(h) == 0, "msi: ClearData succeeds");
  check(is_null(h, 0) == 1 && is_null(h, 1) == 1,
        "msi: ClearData nulls every field");
  check(clear(0) == 6, "msi: ClearData on a bad handle is INVALID_HANDLE");
  check(set_int(0, 1, 1) == 6, "msi: set on a bad handle is INVALID_HANDLE");
  check(get_str_w(0, 1, buf, &cap) == 6,
        "msi: get on a bad handle is INVALID_HANDLE");

  // Installer-service calls: truthful errors, never fake success.
  auto install_w = resolve_fn<u32(TRT_GUEST_ABI*)(const u16*, const u16*)>(
      "msi.dll", "MsiInstallProductW");
  auto query_state =
      resolve_fn<i32(TRT_GUEST_ABI*)(const u16*)>("msi.dll",
                                                  "MsiQueryProductStateW");
  auto enum_products =
      resolve_fn<u32(TRT_GUEST_ABI*)(u32, u16*)>("msi.dll",
                                                 "MsiEnumProductsW");
  check(install_w && install_w(nullptr, nullptr) == 1619,
        "msi: InstallProduct is ERROR_INSTALL_SERVICE_FAILURE");
  check(query_state && query_state(nullptr) == -1,
        "msi: QueryProductState is INSTALLSTATE_UNKNOWN");
  check(enum_products && enum_products(0, nullptr) == 259,
        "msi: EnumProducts is ERROR_NO_MORE_ITEMS");
  auto get_info = resolve_fn<u32(TRT_GUEST_ABI*)(const u16*, const u16*,
                                                  u16*, u32*)>(
      "msi.dll", "MsiGetProductInfoW");
  check(get_info && get_info(nullptr, nullptr, nullptr, nullptr) == 1605,
        "msi: GetProductInfo is ERROR_UNKNOWN_PRODUCT");
  auto open_db = resolve_fn<u32(TRT_GUEST_ABI*)(const u16*, const u16*,
                                                 u32*)>(
      "msi.dll", "MsiOpenDatabaseW");
  check(open_db && open_db(nullptr, nullptr, nullptr) == 87,
        "msi: OpenDatabase with a null path is ERROR_INVALID_PARAMETER");
  const u16 missing[] = {u'C', u':', u'\\', u'n', u'o', u's', u'u', u'c',
                         u'h', u'.', u'm', u's', u'i', 0};
  check(open_db && open_db(missing, nullptr, nullptr) == 2,
        "msi: OpenDatabase of a missing file is ERROR_FILE_NOT_FOUND");

  // CloseHandle: live handle closes, then it is invalid.
  check(close(h) == 0, "msi: CloseHandle succeeds on a live handle");
  check(close(h) == 6, "msi: CloseHandle on a closed handle is INVALID_HANDLE");
  check(close(0) == 6, "msi: CloseHandle(0) is INVALID_HANDLE");
  check(trt_msi_test_live_handles() == 0,
        "msi: no handles leak after the record test");
}

static void test_pe32_ordinal_dispatch() {
  x86_context ctx{};
  x86_cpu_init(&ctx);
  if (!ctx.mem.base) { check(false, "reserve PE32 ordinal test address space"); return; }
  constexpr u32 stack = 0x30000u, resume = 0x10000u;
  struct ordinal_case { u32 number, args, result; };
  // MSI ordinals now return REAL values (bridge_msi.cpp): CloseHandle(0)
  // is ERROR_INVALID_HANDLE (6), QueryProductState is INSTALLSTATE_UNKNOWN
  // (-1), SetExternalUI returns the previous handler (NULL),
  // SummaryInfoSetProperty on an invalid handle is ERROR_INVALID_HANDLE (6).
  // The old 1603 values pinned the previous honest-error stubs.
  // MsiCreateRecord (ordinal 17) is checked separately below: it now
  // returns a LIVE handle instead of 0.
  for (const auto item : {ordinal_case{8, 1, 6},
                          ordinal_case{113, 1, UINT32_MAX}, ordinal_case{137, 3, 0},
                          ordinal_case{153, 6, 6}}) {
    auto fn = trt_resolve_export("msi.dll", nullptr, (u16)item.number);
    check(fn != nullptr, "resolve the MSI ordinal referenced by telemetry");
    if (!fn) continue;
    ctx.regs.eip = trt_pe32_bind_dynamic("msi.dll", nullptr, item.number, fn);
    ctx.regs.esp = stack;
    ctx.execution = X86_EXEC_OK;
    ctx.running = 1;
    x86_mem_write32(&ctx, stack, resume);
    for (u32 i = 1; i <= item.args; ++i) x86_mem_write32(&ctx, stack + i * 4, 0);
    check(x86_step(&ctx) == 0 && ctx.running && ctx.regs.eip == resume &&
              ctx.regs.esp == stack + (item.args + 1) * 4 && ctx.regs.eax == item.result,
          "PE32 MSI ordinal uses the real stack arity and its documented failure value");
  }
  // MsiCreateRecord (ordinal 17) now returns a LIVE handle: create one
  // via the PE32 dispatcher, check it is non-zero, then close it and check
  // ERROR_SUCCESS.
  {
    auto fn = trt_resolve_export("msi.dll", nullptr, (u16)17);
    check(fn != nullptr, "resolve the MSI ordinal referenced by telemetry");
    if (fn) {
      ctx.regs.eip = trt_pe32_bind_dynamic("msi.dll", nullptr, 17, fn);
      ctx.regs.esp = stack;
      ctx.execution = X86_EXEC_OK;
      ctx.running = 1;
      x86_mem_write32(&ctx, stack, resume);
      x86_mem_write32(&ctx, stack + 4, 2);  // cParams = 2
      check(x86_step(&ctx) == 0 && ctx.running && ctx.regs.eip == resume &&
                ctx.regs.esp == stack + 8 && ctx.regs.eax != 0,
            "PE32 MsiCreateRecord returns a live handle");
      const u32 handle = ctx.regs.eax;
      if (handle) {
        auto close_fn = trt_resolve_export("msi.dll", nullptr, (u16)8);
        ctx.regs.eip = trt_pe32_bind_dynamic("msi.dll", nullptr, 8, close_fn);
        ctx.regs.esp = stack;
        ctx.execution = X86_EXEC_OK;
        ctx.running = 1;
        x86_mem_write32(&ctx, stack, resume);
        x86_mem_write32(&ctx, stack + 4, handle);
        check(x86_step(&ctx) == 0 && ctx.running && ctx.regs.eip == resume &&
                  ctx.regs.esp == stack + 8 && ctx.regs.eax == 0,
              "PE32 MsiCloseHandle closes a live record handle");
      }
    }
  }
  // A resolved address alone does not establish the calling convention.
  auto unused = trt_resolve_export("msi.dll", nullptr, 8);
  if (unused) {
    ctx.regs.eip = trt_pe32_bind_dynamic("msi.dll", nullptr, 65534u, unused);
    ctx.regs.esp = stack;
    ctx.running = 1;
    x86_step(&ctx);
    check(!ctx.running && ctx.execution == X86_EXEC_UNHANDLED_TRAP && ctx.regs.esp == stack,
          "PE32 ordinal without a known ABI stops before adjusting the guest stack");
  }
  x86_mem_free(&ctx);
}

static void test_toolhelp_module_walk() {
  const char* kernel = "kernel32.dll";
  auto load_module = resolve_fn<void*(TRT_STDCALL*)(const char*)>(kernel, "GetModuleHandleA");
  auto get_export = resolve_fn<void*(TRT_STDCALL*)(void*, const char*)>(kernel, "GetProcAddress");
  auto close = resolve_fn<int(TRT_STDCALL*)(void*)>(kernel, "CloseHandle");
  auto last_error = resolve_fn<u32(TRT_STDCALL*)()>(kernel, "GetLastError");
  check(load_module && get_export && close && last_error, "resolve dynamic module snapshot primitives");
  if (!load_module || !get_export || !close || !last_error) return;
  auto library = load_module("kernel32legacy.dll");
  auto create = reinterpret_cast<void*(TRT_STDCALL*)(u32, u32)>(get_export(library, "CreateToolhelp32Snapshot"));
  using walk_fn = int (TRT_STDCALL *)(void*, void*);
  auto first = reinterpret_cast<walk_fn>(get_export(library, "Module32First"));
  auto next = reinterpret_cast<walk_fn>(get_export(library, "Module32Next"));
  auto first_w = reinterpret_cast<walk_fn>(get_export(library, "Module32FirstW"));
  check(library && create && first && next && first_w, "resolve Unity's unsuffixed Toolhelp exports dynamically");
  if (!library || !create || !first || !next || !first_w) return;

  trt_image image{};
  image.base = reinterpret_cast<u8*>(0x140000000ull);
  image.size_of_image = 0x4000;
  trt_images_register_main(&image, "sample.exe");
  const auto snapshot = create(8u, 0);
  check(snapshot && snapshot != reinterpret_cast<void*>(uintptr_t(-1)), "snapshot records the registered guest image");
  struct {
    u32 size;
    u8 output[564];
    u32 sentinel;
  } entry{};
  entry.size = 564;
  check(!first(snapshot, &entry) && last_error() == 87, "PE64 ANSI Module32First rejects the unpadded size");
  entry.size = 568;
  entry.sentinel = 0xA5A5A5A5u;
  u64 base = 0;
  int first_ok = first(snapshot, &entry);
  memcpy(&base, entry.output + 20, sizeof(base));
  check(first_ok && entry.size == 568 && base == 0x140000000ull &&
            strcmp((const char*)entry.output + 44, "sample.exe") == 0 && entry.sentinel == 0xA5A5A5A5u,
        "PE64 ANSI Module32First fills the 568-byte layout and leaves the next field intact");
  check(!next(snapshot, &entry) && last_error() == 18, "Module32Next terminates at the end of the snapshot");
  u32 wide[270] = {1080};
  check(first_w(snapshot, wide) && wide[12] == 0x00610073u, "wide snapshot restarts with a UTF-16 name");
  check(close(snapshot) && !first(snapshot, &entry) && last_error() == 6,
        "CloseHandle retires a snapshot and subsequent walks return ERROR_INVALID_HANDLE");
  trt_images_reset();

  x86_context ctx{};
  x86_cpu_init(&ctx);
  if (!ctx.mem.base) { check(false, "reserve PE32 snapshot test address space"); return; }
  image.is_pe32 = true;
  image.guest_base = 0x00400000u;
  trt_images_register_main(&image, "sample32.exe");
  const auto snapshot32 = create(8u, 0);
  ctx.regs.esp = 0x10000u;
  const u32 buffer = 0x20000u;
  x86_mem_write32(&ctx, buffer, 548u);
  x86_mem_write32(&ctx, buffer + 548, 0xA5A5A5A5u);
  x86_mem_write32(&ctx, ctx.regs.esp + 4, (u32)(uintptr_t)snapshot32);
  x86_mem_write32(&ctx, ctx.regs.esp + 8, buffer);
  int nargs = 0, cdecl = 0;
  check(x86_dispatch_import(&ctx, -1, kernel, "Module32First", &nargs, &cdecl) &&
            nargs == 2 && !cdecl && x86_mem_read32(&ctx, buffer + 20) == image.guest_base &&
            x86_mem_read32(&ctx, buffer + 28) == image.guest_base &&
            x86_mem_read32(&ctx, buffer + 548) == 0xA5A5A5A5u,
        "PE32 Module32First uses a 548-byte output and returns guest module addresses");
  x86_mem_write32(&ctx, buffer, 1064u);
  check(x86_dispatch_import(&ctx, -1, kernel, "Module32FirstW", &nargs, &cdecl) &&
            x86_mem_read16(&ctx, buffer + 32) == 's', "PE32 wide Module32First uses a 1064-byte output");
  close(snapshot32);
  x86_mem_free(&ctx);
  trt_images_reset();
}

// Unity 2021+ startup handle/module-walk sequence. The engine resolves the
// UNSUFFIXED ANSI Toolhelp names (CreateToolhelp32Snapshot / Module32First /
// Module32Next), passes the process pseudo-handles (HANDLE)-1 and (HANDLE)-2
// around, and expects the module list to include UnityPlayer.dll,
// GameAssembly.dll and mono-2.0-bdwgc.dll with guest-VA bases. This drives the
// same registries the bridge serves so a routing/validation regression fails
// the gate instead of an Xbox crash at ntdll+0x1642aa.
static void test_unity_invalid_handle_and_module_walk() {
  trt_bridge_register_psapi();
  trt_bridge_register_dbghelp();

  using walk_fn = int (TRT_STDCALL*)(void*, void*);
  auto create = resolve_fn<void*(TRT_STDCALL*)(u32, u32)>(
      "kernel32.dll", "CreateToolhelp32Snapshot");
  auto first_a = resolve_fn<walk_fn>("kernel32.dll", "Module32First");
  auto next_a = resolve_fn<walk_fn>("kernel32.dll", "Module32Next");
  auto first_w = resolve_fn<walk_fn>("kernel32.dll", "Module32FirstW");
  auto next_w = resolve_fn<walk_fn>("kernel32.dll", "Module32NextW");
  auto close = resolve_fn<int(TRT_STDCALL*)(void*)>("kernel32.dll", "CloseHandle");
  auto last_error = resolve_fn<u32(TRT_STDCALL*)()>("kernel32.dll", "GetLastError");
  check(create && first_a && next_a && first_w && next_w && close && last_error,
        "unity: unsuffixed Toolhelp + CloseHandle primitives resolve");
  if (!create || !first_a || !next_a || !first_w || !next_w || !close || !last_error)
    return;

  struct fake_mod {
    trt_image img;
    u8* base;
    u64 size;
    const char* name;
  };
  fake_mod mods[4] = {};
  const char* names[4] = {"Game.exe", "UnityPlayer.dll", "GameAssembly.dll",
                          "mono-2.0-bdwgc.dll"};
  const u64 bases[4] = {0x140000000ull, 0x180000000ull, 0x1C0000000ull,
                        0x200000000ull};
  const u64 sizes[4] = {0x200000ull, 0x400000ull, 0x300000ull, 0x100000ull};
  mods[0].base = reinterpret_cast<u8*>(bases[0]);
  mods[0].size = sizes[0];
  mods[0].img.base = mods[0].base;
  mods[0].img.size_of_image = sizes[0];
  trt_images_register_main(&mods[0].img, names[0]);
  for (int i = 1; i < 4; ++i) {
    mods[i].base = reinterpret_cast<u8*>(bases[i]);
    mods[i].size = sizes[i];
    mods[i].img.base = mods[i].base;
    mods[i].img.size_of_image = sizes[i];
    trt_images_register_alias(&mods[i].img, names[i]);
  }

  const auto snapshot = create(0x8u, 0);
  check(snapshot && snapshot != reinterpret_cast<void*>(uintptr_t(-1)),
        "unity: CreateToolhelp32Snapshot records the guest module list");
  if (!snapshot || snapshot == reinterpret_cast<void*>(uintptr_t(-1))) {
    trt_images_reset();
    return;
  }

  // PE64 wide walk: every Unity module is present with its real base/size.
  const auto wide_eq = [](const u8* p, const char* ascii) {
    for (size_t i = 0;; ++i) {
      u16 c = 0;
      memcpy(&c, p + i * 2, sizeof(c));
      const u16 a = (u16)(unsigned char)ascii[i];
      if (c != a) return false;
      if (a == 0) return true;
    }
  };
  u8 wide[1080] = {};
  *reinterpret_cast<u32*>(wide) = sizeof(wide);
  bool saw[4] = {};
  int ok = first_w(snapshot, wide);
  while (ok) {
    u64 base = 0, image_size = 0;
    memcpy(&base, wide + 24, sizeof(base));
    memcpy(&image_size, wide + 32, sizeof(image_size));
    for (int i = 0; i < 4; ++i) {
      if (wide_eq(wide + 48, names[i])) {
        saw[i] = true;
        check(base == bases[i] && image_size == sizes[i],
              "unity: wide Module32 walk reports the registered base and size");
      }
    }
    ok = next_w(snapshot, wide);
  }
  check(saw[0] && saw[1] && saw[2] && saw[3] && last_error() == 18,
        "unity: module walk sees exe + UnityPlayer/GameAssembly/mono, then ERROR_NO_MORE_FILES");

  // Unsuffixed ANSI export: 568-byte MODULEENTRY32A with the exe first.
  u8 ansi[568] = {};
  *reinterpret_cast<u32*>(ansi) = sizeof(ansi);
  check(first_a(snapshot, ansi) == 1 &&
            strcmp(reinterpret_cast<const char*>(ansi + 48), "Game.exe") == 0,
        "unity: unsuffixed Module32First fills the 568-byte ANSI layout");

  check(close(snapshot) == 1 &&
            first_w(snapshot, wide) == 0 && last_error() == 6,
        "unity: CloseHandle retires the snapshot and later walks are ERROR_INVALID_HANDLE");

  // PSAPI consumes the same registry: pseudo process handles are accepted and
  // the handles it hands back are the real module handles.
  auto enum_mods = resolve_fn<int(TRT_GUEST_ABI*)(void*, void**, u32, u32*)>(
      "psapi.dll", "K32EnumProcessModules");
  auto base_name_w = resolve_fn<int(TRT_GUEST_ABI*)(void*, void*, u16*, u32)>(
      "psapi.dll", "K32GetModuleBaseNameW");
  auto file_name_w = resolve_fn<int(TRT_GUEST_ABI*)(void*, void*, u16*, u32)>(
      "psapi.dll", "K32GetModuleFileNameExW");
  check(enum_mods && base_name_w && file_name_w,
        "unity: psapi module enumeration resolves");
  if (enum_mods && base_name_w && file_name_w) {
    void* handles[8] = {};
    u32 needed = 0;
    const int n = enum_mods(reinterpret_cast<void*>(uintptr_t(-1)), handles,
                            sizeof(handles), &needed);
    check(n == 1 && needed == 4u * 8u &&
              handles[0] == mods[0].base && handles[1] == mods[1].base &&
              handles[2] == mods[2].base && handles[3] == mods[3].base,
          "unity: K32EnumProcessModules returns the guest module handles");
    u16 wname[64] = {};
    const int nlen = base_name_w(reinterpret_cast<void*>(uintptr_t(-2)),
                                 handles[1], wname, 64);
    check(nlen == (int)strlen("UnityPlayer.dll") && wname[0] == 'U' &&
              wname[2] == 'i',
          "unity: (HANDLE)-2 base-name lookup resolves a Unity module handle");
    u16 fname[64] = {};
    const int flen = file_name_w(reinterpret_cast<void*>(uintptr_t(-1)),
                                 handles[2], fname, 64);
    check(flen == (int)strlen("GameAssembly.dll") && fname[0] == 'G' &&
              fname[3] == 'e',
          "unity: (HANDLE)-1 file-name lookup resolves a Unity module handle");
  }

  // (HANDLE)-1 / (HANDLE)-2 and DuplicateHandle results accepted uniformly.
  auto ideal = resolve_fn<int(TRT_STDCALL*)(void*, void*)>(
      "kernel32.dll", "GetThreadIdealProcessorEx");
  auto dup = resolve_fn<int(TRT_STDCALL*)(void*, void*, void*, void**, u32, int,
                                          u32)>("kernel32.dll", "DuplicateHandle");
  check(ideal && dup, "unity: process/thread handle queries resolve");
  if (ideal && dup) {
    u8 pnum[8] = {};
    check(ideal(reinterpret_cast<void*>(uintptr_t(-1)), pnum) != 0,
          "unity: (HANDLE)-1 accepted by thread queries");
    check(ideal(reinterpret_cast<void*>(uintptr_t(-2)), pnum) != 0,
          "unity: (HANDLE)-2 accepted by thread queries");
    void* dup_proc = nullptr;
    check(dup(reinterpret_cast<void*>(uintptr_t(-1)),
              reinterpret_cast<void*>(uintptr_t(-1)),
              reinterpret_cast<void*>(uintptr_t(-1)), &dup_proc, 0, 0, 0) == 1 &&
              dup_proc == reinterpret_cast<void*>(uintptr_t(-1)),
          "unity: DuplicateHandle of the process pseudo-handle stays usable");
    void* dup_thread = nullptr;
    check(dup(reinterpret_cast<void*>(uintptr_t(-1)),
              reinterpret_cast<void*>(uintptr_t(-2)),
              reinterpret_cast<void*>(uintptr_t(-1)), &dup_thread, 0, 0, 0) == 1 &&
              dup_thread != nullptr && ideal(dup_thread, pnum) != 0,
          "unity: DuplicateHandle result is accepted by handle-taking APIs");
  }

  // dbghelp uses the same process pseudo-handle for symbol/module queries.
  auto sym_init = resolve_fn<int(TRT_GUEST_ABI*)(void*, const u16*, int)>(
      "dbghelp.dll", "SymInitializeW");
  auto sym_cleanup = resolve_fn<int(TRT_GUEST_ABI*)(void*)>(
      "dbghelp.dll", "SymCleanup");
  auto sym_set_path = resolve_fn<int(TRT_GUEST_ABI*)(void*, const u16*)>(
      "dbghelp.dll", "SymSetSearchPathW");
  auto sym_get_path = resolve_fn<int(TRT_GUEST_ABI*)(void*, u16*, u32)>(
      "dbghelp.dll", "SymGetSearchPathW");
  auto sym_mod_info = resolve_fn<int(TRT_GUEST_ABI*)(void*, u64, void*)>(
      "dbghelp.dll", "SymGetModuleInfoW64");
  auto sym_mod_base = resolve_fn<u64(TRT_GUEST_ABI*)(void*, u64)>(
      "dbghelp.dll", "SymGetModuleBase64");
  check(sym_init && sym_cleanup && sym_set_path && sym_get_path &&
            sym_mod_info && sym_mod_base,
        "unity: dbghelp symbol/module surface resolves");
  if (sym_init && sym_cleanup && sym_set_path && sym_get_path &&
      sym_mod_info && sym_mod_base) {
    const u16 search[] = {'s','r','v','*','C',':','\\','s','y','m',0};
    const void* proc = reinterpret_cast<void*>(uintptr_t(-1));
    check(sym_init(const_cast<void*>(proc), nullptr, 1) != 0,
          "unity: SymInitialize accepts (HANDLE)-1");
    check(sym_set_path(const_cast<void*>(proc), search) == 1,
          "unity: SymSetSearchPathW accepts (HANDLE)-1");
    u16 got_path[32] = {};
    check(sym_get_path(const_cast<void*>(proc), got_path, 32) == 1 &&
              got_path[0] == 's' && got_path[3] == '*',
          "unity: SymGetSearchPathW round-trips under (HANDLE)-1");
    struct {
      u32 size;
      u8 body[600];
    } mod_info = {};
    mod_info.size = sizeof(mod_info);
    const u64 addr = bases[1] + 0x1234ull;
    check(sym_mod_info(const_cast<void*>(proc), addr, &mod_info) == 1,
          "unity: SymGetModuleInfoW64 accepts (HANDLE)-1 for a Unity address");
    u64 mod_base = 0;
    memcpy(&mod_base, mod_info.body + 4, sizeof(mod_base));
    const u16* mod_name =
        reinterpret_cast<const u16*>(mod_info.body + 4 + 24);
    check(mod_base == bases[1] && mod_name[0] == 'U' && mod_name[1] == 'n',
          "unity: dbghelp module info reports UnityPlayer.dll and its base");
    check(sym_mod_base(const_cast<void*>(proc), addr) == 0,
          "unity: SymGetModuleBase64 stays honest with no symbol table");
    check(sym_cleanup(const_cast<void*>(proc)) == 1,
          "unity: SymCleanup accepts (HANDLE)-1");
  }
  trt_images_reset();

  // PE32 guest: the registry handle is the guest VA, not the host mapping, so
  // a 32-bit Unity engine can dereference every handle EnumProcessModules
  // returns. This is the same value the Toolhelp walk publishes.
  trt_image pe32 = {};
  pe32.base = reinterpret_cast<u8*>(uintptr_t(0x7f0000000000ull));
  pe32.guest_base = 0x00400000u;
  pe32.size_of_image = 0x10000;
  pe32.is_pe32 = 1;
  trt_images_register_main(&pe32, "UnityPE32.exe");
  if (enum_mods && base_name_w) {
    void* handles[1] = {};
    u32 needed = 0;
    const int n = enum_mods(reinterpret_cast<void*>(uintptr_t(-1)), handles,
                            sizeof(handles), &needed);
    check(n == 1 && needed == 8u &&
              handles[0] == reinterpret_cast<void*>(uintptr_t(pe32.guest_base)),
          "unity: PE32 K32EnumProcessModules returns the guest-VA module handle");
    u16 wname[64] = {};
    check(base_name_w(reinterpret_cast<void*>(uintptr_t(-1)), handles[0], wname,
                      64) > 0 && wname[0] == 'U',
          "unity: PE32 module handle resolves back to its name");
  }
  trt_images_reset();
}

static void test_pe32_ansi_strings() {
  x86_context ctx{};
  x86_cpu_init(&ctx);
  check(ctx.mem.base != nullptr, "reserve PE32 string test address space");
  if (!ctx.mem.base) return;
  ctx.regs.esp = 0x30000u;
  ctx.regs.eip = 0xF0000010u;
  const u32 source = 0x20FFEu, dest = 0x22FFEu;
  const char name[] = "valve", extension[] = ".dll";
  memcpy(ctx.mem.base + source, name, sizeof(name));
  memcpy(ctx.mem.base + source + 16, extension, sizeof(extension));

  int nargs = 0, is_cdecl = 0;
  const auto call = [&](const char* dll, const char* name, u32 d, u32 s) {
    ctx.running = 1;
    ctx.execution = X86_EXEC_OK;
    x86_mem_write32(&ctx, ctx.regs.esp, 0x10000);
    x86_mem_write32(&ctx, ctx.regs.esp + 4, d);
    x86_mem_write32(&ctx, ctx.regs.esp + 8, s);
    return x86_dispatch_import(&ctx, -1, dll, name, &nargs, &is_cdecl);
  };

  unsigned code_page = dest >> X86_PAGE_SHIFT;
  ctx.code_pages[code_page >> 6] |= 1ull << (code_page & 63);
  unsigned old_epoch = ctx.code_epoch;
  u32 result = call("msvcrt.dll", "strcpy", dest, source);
  check(result == dest && nargs == 2 && is_cdecl, "PE32 strcpy returns the guest VA with cdecl ABI");
  check(memcmp(ctx.mem.base + dest, name, sizeof(name)) == 0 && ctx.code_epoch > old_epoch,
        "PE32 strcpy copies across a page and invalidates translated code");
  // Use the returned destination exactly as a guest chaining these calls would.
  if (result == dest) {
    check(call("api-ms-win-crt-string-l1-1-0.dll", "strcat", result, source + 16) == dest &&
              nargs == 2 && is_cdecl && memcmp(ctx.mem.base + dest, "valve.dll", 10) == 0,
          "PE32 CRT string API-set appends to the guest destination");
  }
  check(call("kernel32legacy.dll", "lstrcpyA", dest, source) == dest && nargs == 2 && !is_cdecl,
        "PE32 Win32 string copy returns a guest VA with stdcall ABI");
  check(call("kernel32.dll", "lstrcpyA", 0, source) == 0 && ctx.running,
        "PE32 lstrcpyA returns NULL for an invalid destination");

  if (result == dest) {
    constexpr u32 end = 0xFFFFFFFDu;
    memcpy(ctx.mem.base + end, "xyz", 3);
    check(call("msvcrt.dll", "strcpy", end, source) == 0 && !ctx.running &&
              ctx.execution == X86_EXEC_GUEST_ERROR && memcmp(ctx.mem.base + end, "xyz", 3) == 0,
          "PE32 CRT copy past the reservation faults in the guest before writing");
    check(call("msvcrt.dll", "strcpy", dest, end) == 0 && !ctx.running &&
              ctx.execution == X86_EXEC_GUEST_ERROR,
          "PE32 CRT copy rejects an unterminated source at the reservation boundary");
    check(call("kernel32.dll", "lstrcpyA", end, source) == 0 && ctx.running,
          "PE32 Win32 copy rejects the same destination without stopping the guest");
  }
  x86_mem_free(&ctx);
}

static void test_pe32_launcher(unsigned soak_seconds = 0) {
  constexpr u32 ansi_app = 0x21000, ansi_cmd = 0x21100, wide_app = 0x21200;
  constexpr u32 startup = 0x22000, info = 0x23000;
  constexpr u32 witness = 0xC1A05E55u;
  x86_context ctx{};
  x86_cpu_init(&ctx);
  const bool mapped = x86_mem_commit(&ctx, 0x20000, 0x10000) == 0;
  check(mapped, "map PE32 launcher fixture");
  if (!mapped) { x86_mem_free(&ctx); return; }
  ctx.regs.esp = 0x2F000;
  constexpr char app[] = "launcher-fixture.exe";
  constexpr char cmd[] = "launcher-fixture.exe --probe";
  memcpy(ctx.mem.base + ansi_app, app, sizeof(app));
  memcpy(ctx.mem.base + ansi_cmd, cmd, sizeof(cmd));
  for (size_t i = 0; i < sizeof(app); ++i) x86_mem_write16(&ctx, wide_app + 2 * i, (u8)app[i]);
  x86_mem_write32(&ctx, startup, 68); // sizeof(STARTUPINFO) in the PE32 ABI

  int nargs = 0, cdecl_call = 0;
  auto invoke = [&](const char* name, std::initializer_list<u32> args,
                    const char* module = "kernel32.dll") {
    u32 at = ctx.regs.esp + 4;
    for (u32 arg : args) { x86_mem_write32(&ctx, at, arg); at += sizeof(u32); }
    return x86_dispatch_import(&ctx, -1, module, name, &nargs, &cdecl_call);
  };
  auto seed_output = [&] {
    for (u32 offset = 0; offset < 24; offset += 4) x86_mem_write32(&ctx, info + offset, witness);
  };
  auto adjacent_intact = [&] {
    return x86_mem_read32(&ctx, info + 16) == witness &&
           x86_mem_read32(&ctx, info + 20) == witness;
  };
  const auto previous_hook = trt_boot_spawn_hook;
  const auto start = std::chrono::steady_clock::now();
  const auto until = start + std::chrono::seconds(soak_seconds);
  size_t cycles = 0;
  const auto failures_at_start = g_fail;
  do {
    seed_output();
    trt_boot_spawn_hook = nullptr;
    const u32 denied = invoke("CreateProcessW", {wide_app, 0, 0, 0, 0, 0, 0, 0, startup, info},
                              "api-ms-win-core-processthreads-l1-1-0.dll");
    check(denied == 0 && nargs == 10 && !cdecl_call,
          "forwarded PE32 CreateProcessW preserves the normal result and stack width");
    const u32 last_error = invoke("GetLastError", {}, "api-ms-win-core-errorhandling-l1-1-0.dll");
    check(last_error == 5 && nargs == 0 && !cdecl_call,
          "forwarded GetLastError reads the PE32 launcher error");
    check(x86_mem_read32(&ctx, info) == 0 && x86_mem_read32(&ctx, info + 12) == 0 &&
          adjacent_intact(), "PE32 denial only writes the 16-byte PROCESS_INFORMATION");

    seed_output();
    trt_boot_spawn_hook = model_launcher_child;
    const u32 created = invoke("CreateProcessA", {ansi_app, ansi_cmd, 0, 0, 0, 0, 0, 0, startup, info});
    const u32 child = x86_mem_read32(&ctx, info);
    check(created == 1 && nargs == 10 && !cdecl_call && child &&
          x86_mem_read32(&ctx, info + 4) == 0 && x86_mem_read32(&ctx, info + 8) == 7300 &&
          x86_mem_read32(&ctx, info + 12) == 0 && adjacent_intact(),
          "PE32 CreateProcessA marshals the modeled child fields without touching adjacent data");
    if (created && child && child != witness) {
      check(invoke("WaitForSingleObject", {child, 0}, "api-ms-win-core-synch-l1-2-0.dll") == 0 && nargs == 2,
            "process handle stays opaque when a PE32 caller waits on it");
      check(invoke("CloseHandle", {child}, "api-ms-win-core-handle-l1-1-0.dll") == 1 && nargs == 1,
            "PE32 caller closes the modeled process handle");
    }
    ++cycles;
  } while (g_fail == failures_at_start && std::chrono::steady_clock::now() < until);

  trt_boot_spawn_hook = previous_hook;
  x86_mem_free(&ctx);
  if (soak_seconds) {
    const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start);
    printf("PE32 launcher soak: %zu cycles in %.2f seconds\n", cycles, elapsed.count());
  }
}

static void test_d3dx10_matrix_math() {
  using Mat4 = float*(TRT_GUEST_ABI*)(float*, float, float, float);
  using MatMul = float*(TRT_GUEST_ABI*)(float*, const float*, const float*);
  using MatOrtho = float*(TRT_GUEST_ABI*)(float*, float, float, float, float,
                                          float, float);
  auto translate = resolve_fn<Mat4>("d3dx10_43.dll", "D3DXMatrixTranslation");
  auto scale = resolve_fn<Mat4>("d3dx10_43.dll", "D3DXMatrixScaling");
  auto multiply = resolve_fn<MatMul>("d3dx10_43.dll", "D3DXMatrixMultiply");
  auto ortho = resolve_fn<MatOrtho>("d3dx10_43.dll",
                                    "D3DXMatrixOrthoOffCenterLH");
  check(translate && scale && multiply && ortho, "D3DX10 matrix fns resolve");
  if (!translate || !scale || !multiply || !ortho) return;
  float t[16], sc[16], m[16], o[16];
  translate(t, 1.0f, 2.0f, 3.0f);
  check(t[0] == 1 && t[5] == 1 && t[10] == 1 && t[15] == 1 && t[12] == 1 &&
            t[13] == 2 && t[14] == 3 && t[1] == 0 && t[4] == 0,
        "D3DXMatrixTranslation exact");
  scale(sc, 2.0f, 3.0f, 4.0f);
  check(sc[0] == 2 && sc[5] == 3 && sc[10] == 4 && sc[15] == 1 &&
            sc[12] == 0,
        "D3DXMatrixScaling exact");
  multiply(m, t, sc);
  check(m[0] == 2 && m[5] == 3 && m[10] == 4 && m[12] == 2 && m[13] == 6 &&
            m[14] == 12 && m[15] == 1,
        "D3DXMatrixMultiply T*S exact");
  ortho(o, -1.0f, 1.0f, -1.0f, 1.0f, 0.0f, 1.0f);
  check(o[0] == 1 && o[5] == 1 && o[10] == 1 && o[12] == 0 && o[13] == 0 &&
            o[14] == 0 && o[15] == 1,
        "D3DXMatrixOrthoOffCenterLH exact");
}


static void test_oledlg_module() {
  // SONIC MEGA COLLECTION PLUS's configurater.exe imports oledlg.dll by
  // ordinal and exited (code 19) when the module did not resolve
  // (telemetry 2026-12-06, 7 records). The whole standard table must
  // resolve, by name and by ordinal, with dialog-Cancel semantics.
  auto insert_obj = resolve_fn<u32(TRT_GUEST_ABI*)(void*)>(
      "oledlg.dll", "OleUIInsertObjectA");
  check(insert_obj != nullptr, "oledlg!OleUIInsertObjectA resolves");
  if (insert_obj)
    check(insert_obj(nullptr) == 1,
          "OleUIInsertObjectA returns OLEUI_CANCEL (no OLE UI)");
  auto by_ord3 = trt_resolve_export("oledlg.dll", nullptr, (u16)3);
  check(by_ord3 == (void*)insert_obj,
        "oledlg ordinal 3 is OleUIInsertObjectA");
  auto change_src = resolve_fn<u32(TRT_GUEST_ABI*)(void*)>(
      "oledlg.dll", "OleUIChangeSourceA");
  check(trt_resolve_export("oledlg.dll", nullptr, (u16)12) ==
            (void*)change_src,
        "oledlg ordinal 12 is OleUIChangeSourceA");
  auto add_verbs = resolve_fn<u32(TRT_GUEST_ABI*)(
      void*, const char*, i32, i32, i32, i32, i32, i32, void*)>(
      "oledlg.dll", "OleUIAddVerbMenuA");
  check(add_verbs != nullptr &&
            add_verbs(nullptr, nullptr, 0, 0, 0, 0, 0, 0, nullptr) == 0,
        "OleUIAddVerbMenuA adds no verbs and returns FALSE");
  auto can_conv = resolve_fn<i32(TRT_GUEST_ABI*)(void*, i32, i32)>(
      "oledlg.dll", "OleUICanConvertOrActivateAs");
  check(can_conv != nullptr && can_conv(nullptr, 0, 0) < 0,
        "OleUICanConvertOrActivateAs fails (no conversion data)");
  auto prompt = resolve_fn<i32(TRT_GUEST_ABI*)(i32, void*)>(
      "oledlg.dll", "OleUIPromptUserA");
  check(prompt != nullptr && prompt(0, nullptr) == 2,
        "OleUIPromptUserA returns IDCANCEL");
  check(trt_resolve_module(nullptr, "oledlg.dll", "OleUIPromtUserW", 0) !=
            nullptr,
        "oledlg also resolves under the SDK's OleUIPromtUser spelling");
  check(trt_abi_arg_count("oledlg.dll", "OleUIAddVerbMenuA") == 9,
        "oledlg OleUIAddVerbMenuA has a 9-arg ABI entry");
  check(trt_abi_arg_count("oledlg.dll", "OleUIUpdateLinksW") == 4,
        "oledlg OleUIUpdateLinksW has a 4-arg ABI entry");
  check(trt_abi_arg_count("oledlg.dll", "OleUIInsertObjectA") == 1,
        "oledlg OleUIInsertObjectA has a 1-arg ABI entry");

  // End-to-end PE32 dispatch of an ordinal import: correct stack arity
  // and the documented Cancel result.
  x86_context ctx{};
  x86_cpu_init(&ctx);
  if (!ctx.mem.base) { check(false, "reserve PE32 oledlg test address space"); return; }
  constexpr u32 stack = 0x30000u, resume = 0x10000u;
  auto fn = trt_resolve_export("oledlg.dll", nullptr, (u16)3);
  if (fn) {
    ctx.regs.eip = trt_pe32_bind_dynamic("oledlg.dll", nullptr, 3u, fn);
    ctx.regs.esp = stack;
    ctx.execution = X86_EXEC_OK;
    ctx.running = 1;
    x86_mem_write32(&ctx, stack, resume);
    x86_mem_write32(&ctx, stack + 4, 0);
    check(x86_step(&ctx) == 0 && ctx.running && ctx.regs.eip == resume &&
              ctx.regs.esp == stack + 8 && ctx.regs.eax == 1,
          "PE32 oledlg ordinal 3 dispatches with 1-arg arity, returns Cancel");
  }
  x86_mem_free(&ctx);
}

// advapi32 CryptoAPI key half: PLAINTEXTKEYBLOB import, AES-256 CBC against
// the NIST SP 800-38A vector, RC4 against the classic Key/Plaintext vector,
// blob export round-trip. Muck and ULTRAKILL Demo exited 127 in telemetry
// right after CryptImportKey + CryptEncrypt fell through to the OS.
extern "C" int TRT_GUEST_ABI trt_CryptImportKey(u64, const u8*, u32, u64, u32, u64*);
extern "C" int TRT_GUEST_ABI trt_CryptEncrypt(u64, u64, int, u32, u8*, u32*, u32);
extern "C" int TRT_GUEST_ABI trt_CryptDecrypt(u64, u64, int, u32, u8*, u32*);
extern "C" int TRT_GUEST_ABI trt_CryptDestroyKey(u64);
extern "C" int TRT_GUEST_ABI trt_CryptExportKey(u64, u64, u32, u32, u8*, u32*);
extern "C" int TRT_GUEST_ABI trt_CryptSetKeyParam(u64, u32, const u8*, u32);

// ntdll!LdrGetProcedureAddress: the loader path UnityPlayer actually uses.
// Resolves through the bridge (synthetic kernel32 handle here), returns
// STATUS_PROCEDURE_NOT_FOUND + a telemetry-visible log line for misses.
static void test_ldr_get_procedure_address() {
  auto get_handle =
      resolve_fn<void*(TRT_STDCALL*)(const u16*)>("kernel32.dll",
                                                  "GetModuleHandleW");
  check(get_handle != nullptr, "ldr: GetModuleHandleW resolves");
  if (!get_handle) return;
  static const u16 k_kernel32[] = {'k', 'e', 'r', 'n', 'e', 'l', '3',
                                   '2', '.', 'd', 'l', 'l', 0};
  void* h = get_handle(k_kernel32);
  check(h != nullptr, "ldr: kernel32 module handle");
  if (!h) return;
  struct ansi_str {
    u16 len;
    u16 max;
    const char* buf;
  };
  auto ldr = resolve_fn<u32(TRT_GUEST_ABI*)(void*, const ansi_str*, u32,
                                            void**)>(
      "ntdll.dll", "LdrGetProcedureAddress");
  check(ldr != nullptr, "ldr: ntdll!LdrGetProcedureAddress resolves");
  if (!ldr) return;
  ansi_str as{11, 12, "CreateFileW"};
  void* out = nullptr;
  check(ldr(h, &as, 0, &out) == 0 && out != nullptr,
        "ldr: resolves CreateFileW from kernel32");
  ansi_str bad{14, 15, "NoSuchApi12345"};
  check(ldr(h, &bad, 0, &out) == 0xC000007Au,
        "ldr: missing name -> STATUS_PROCEDURE_NOT_FOUND");
  check(ldr(nullptr, &as, 0, &out) == 0xC0000135u,
        "ldr: null handle -> STATUS_DLL_NOT_FOUND");
}

// Batch-3 small sets: shlwapi A-paths, user32 menu/mouse leftovers, winmm
// midi/mmio, comctl32 ordinal 17, the Video-for-Windows modules, and
// crypt32 CryptEncodeObject with byte-exact DER checks.
static void test_batch3_small_sets() {
  // shlwapi: real string logic
  auto rfs = resolve_fn<int(TRT_GUEST_ABI*)(char*)>("shlwapi.dll",
                                                    "PathRemoveFileSpecA");
  check(rfs != nullptr, "batch3: shlwapi!PathRemoveFileSpecA resolves");
  if (rfs) {
    char p[] = "C:\\games\\foo\\bar.exe";
    check(rfs(p) == 1 && strcmp(p, "C:\\games\\foo") == 0,
          "batch3: PathRemoveFileSpecA strips the file part");
  }
  check(resolve_fn<int(TRT_GUEST_ABI*)(const char*)>("shlwapi.dll",
                                                      "PathIsDirectoryA") !=
            nullptr,
        "batch3: shlwapi!PathIsDirectoryA resolves");
  // user32 leftovers
  auto count = resolve_fn<int(TRT_STDCALL*)(void*)>("user32.dll",
                                                    "GetMenuItemCount");
  check(count != nullptr, "batch3: user32!GetMenuItemCount resolves");
  if (count) {
    check(count(create_test_menu(false)) == 0,
          "batch3: bridge menu has zero items");
    check(count(nullptr) == -1, "batch3: null menu -> -1");
  }
  auto swap = resolve_fn<int(TRT_STDCALL*)(int)>("user32.dll",
                                                 "SwapMouseButton");
  check(swap != nullptr, "batch3: user32!SwapMouseButton resolves");
  if (swap) {
    check(swap(1) == 0 && swap(0) == 1,
          "batch3: SwapMouseButton reports the previous state");
  }
  check(resolve_fn<int(TRT_STDCALL*)(void*, u32, int, void*)>(
            "user32.dll", "GetMenuItemInfoA") != nullptr,
        "batch3: user32!GetMenuItemInfoA resolves");
  check(resolve_fn<int(TRT_STDCALL*)(void*, u32, int, const void*)>(
            "user32.dll", "SetMenuItemInfoA") != nullptr,
        "batch3: user32!SetMenuItemInfoA resolves");
  check(resolve_fn<void*(TRT_STDCALL*)(void*, const char*)>("user32.dll",
                                                            "LoadMenuA") !=
            nullptr,
        "batch3: user32!LoadMenuA resolves");
  // winmm
  auto fourcc = resolve_fn<u32(TRT_GUEST_ABI*)(const char*, u32)>(
      "winmm.dll", "mmioStringToFOURCCA");
  check(fourcc != nullptr, "batch3: winmm!mmioStringToFOURCCA resolves");
  if (fourcc)
    check(fourcc("WAVE", 0) == 0x45564157u,
          "batch3: mmioStringToFOURCCA packs WAVE");
  check(resolve_fn<u32(TRT_GUEST_ABI*)(u64, u32*)>("winmm.dll",
                                                   "midiInGetID") != nullptr,
        "batch3: winmm!midiInGetID resolves");
  // comctl32 ordinal 17 = InitCommonControls
  check(trt_resolve_export("comctl32.dll", nullptr, (u16)17) != nullptr,
        "batch3: comctl32 ordinal 17 resolves");
  // Video for Windows family
  auto avi_open = resolve_fn<i32(TRT_GUEST_ABI*)(void**, const char*, u32,
                                                 void*)>(
      "avifil32.dll", "AVIFileOpenA");
  check(avi_open != nullptr, "batch3: avifil32!AVIFileOpenA resolves");
  if (avi_open) {
    void* f = (void*)(uintptr_t)1;
    // A missing file honestly fails AVIERR_FILEOPEN now (the old stub
    // answered AVIERR_BADFORMAT for every open); a non-AVI file still
    // fails AVIERR_BADFORMAT (covered by test_avifil32).
    check(avi_open(&f, "x.avi", 0, nullptr) == (i32)0x8004406f && !f,
          "batch3: AVIFileOpenA fails FILEOPEN and nulls the handle");
  }
  check(resolve_fn<u32(TRT_GUEST_ABI*)(u32, u32, const void*, void*, u32)>(
            "msvfw32.dll", "ICLocate") != nullptr,
        "batch3: msvfw32!ICLocate resolves");
  check(resolve_fn<i32(TRT_GUEST_ABI*)(u32, char*, i32, char*, i32)>(
            "avicap32.dll", "capGetDriverDescriptionA") != nullptr,
        "batch3: avicap32!capGetDriverDescriptionA resolves");
  // crypt32 CryptEncodeObject: byte-exact DER
  struct blob {
    u32 cb;
    u8* pb;
  };
  struct name_value {
    u32 value_type;
    blob value;
  };
  struct rdn_attr {
    const char* oid;
    u32 value_type;
    blob value;
  };
  struct rdn {
    u32 count;
    rdn_attr* attrs;
  };
  struct name_info {
    u32 count;
    rdn* rdns;
  };
  auto encode = resolve_fn<int(TRT_GUEST_ABI*)(u32, const char*, const void*,
                                               u8*, u32*)>(
      "crypt32.dll", "CryptEncodeObject");
  check(encode != nullptr, "batch3: crypt32!CryptEncodeObject resolves");
  if (encode) {
    u8 ben[] = {'B', 'e', 'n'};
    u8 out[64];
    u32 out_len = 0;
    rdn_attr attr{"2.5.4.3", 4, {3, ben}};
    rdn one_rdn{1, &attr};
    name_info ni{1, &one_rdn};
    static const u8 want_name[16] = {0x30, 0x0E, 0x31, 0x0C, 0x30, 0x0A,
                                     0x06, 0x03, 0x55, 0x04, 0x03, 0x13,
                                     0x03, 'B',  'e',  'n'};
    out_len = sizeof(out);
    check(encode(1, (const char*)(uintptr_t)7, &ni, out, &out_len) == 1 &&
              out_len == 16 && memcmp(out, want_name, 16) == 0,
          "batch3: X509_NAME DER is byte-exact");
  }
}

// Batch 6/7: PE64 CRT tails resolve (vc10 C++ surface, vcruntime handler
// slots) and the d3dx9_29 gap set lands with correct math.
// run62: Borderlands 2 (host_fault 0xc0000005 tiramisu.exe+0x4dc811,
// 0.2.51.0) + Nidhogg (guest_fault 0xc0000005, 0.2.51.0). Behavioural
// checks for the new bridge functions, not just resolution.
static void test_batch62_bl2_nidhogg() {
  // d3dx9_43: the four new functions behave like D3DX.
  for (unsigned sdk = 24; sdk <= 43; ++sdk) {
    char dll[24];
    snprintf(dll, sizeof(dll), "d3dx9_%u.dll", sdk);
    auto check_ver = resolve_fn<int(TRT_GUEST_ABI*)(u32, u32)>(dll, "D3DXCheckVersion");
    check(check_ver && check_ver(32, sdk) && !check_ver(31, sdk) &&
          !check_ver(32, sdk - 1) && !check_ver(32, sdk + 1),
          "D3DX checks both SDK versions against the requested DLL");
    check(trt_abi_arg_count(dll, "D3DXCheckVersion") == 2 &&
          !x86_is_cdecl(dll, "D3DXCheckVersion"), "PE32 D3DX version check consumes two DWORDs");
  }
  auto mute = resolve_fn<int(TRT_GUEST_ABI*)(int)>(
      "d3dx9_43.dll", "D3DXDebugMute");
  check(mute != nullptr, "run62: D3DXDebugMute resolves");
  if (mute) {
    check(mute(1) == 0 && mute(0) == 1 && mute(0) == 0,
          "run62: D3DXDebugMute returns the previous state");
  }
  auto vec2 = resolve_fn<void(TRT_GUEST_ABI*)(float*, const float*,
                                             const float*)>(
      "d3dx9_43.dll", "D3DXVec2TransformCoord");
  check(vec2 != nullptr, "run62: D3DXVec2TransformCoord resolves");
  if (vec2) {
    const float ident[16] = {1, 0, 0, 0, 0, 1, 0, 0,
                             0, 0, 1, 0, 0, 0, 0, 1};
    const float v[2] = {3.0f, 4.0f};
    float out[2] = {0, 0};
    vec2(out, v, ident);
    check(out[0] == 3.0f && out[1] == 4.0f,
          "run62: Vec2TransformCoord is identity under identity");
    float tr[16];
    memcpy(tr, ident, sizeof(tr));
    tr[12] = 10.0f; tr[13] = 20.0f;
    vec2(out, v, tr);
    check(out[0] == 13.0f && out[1] == 24.0f,
          "run62: Vec2TransformCoord applies the translation row");
  }
  auto pre = resolve_fn<int(TRT_GUEST_ABI*)(const char*, u32, const void*,
                                            const void*, void**, void**)>(
      "d3dx9_43.dll", "D3DXPreprocessShader");
  check(pre != nullptr, "run62: D3DXPreprocessShader resolves");
  if (pre) {
    const char* src_txt = "float4 main() : SV_Target { return 1; }";
    void* code = nullptr;
    void* errors = nullptr;
    check(pre(src_txt, (u32)strlen(src_txt), nullptr, nullptr, &code,
              &errors) == 0 && code != nullptr && errors == nullptr,
          "run62: D3DXPreprocessShader succeeds with no errors");
    if (code) {
      void** vt = *(void***)code;
      auto get_ptr = reinterpret_cast<void*(TRT_GUEST_ABI*)(void*)>(vt[3]);
      auto get_size = reinterpret_cast<u32(TRT_GUEST_ABI*)(void*)>(vt[4]);
      check(get_size(code) == (u32)strlen(src_txt) &&
                memcmp(get_ptr(code), src_txt, strlen(src_txt)) == 0,
            "run62: D3DXPreprocessShader returns the source unchanged");
      auto rel = reinterpret_cast<u32(TRT_GUEST_ABI*)(void*)>(vt[2]);
      check(rel(code) == 0, "run62: PreprocessShader buffer releases");
    }
  }
  // d3dx9_43 + rpcrt4 ABI entries (the conformance ratchet needs them).
  check(trt_abi_arg_count("d3dx9_43.dll", "D3DXCheckVersion") == 2 &&
            trt_abi_arg_count("d3dx9_43.dll", "D3DXDebugMute") == 1 &&
            trt_abi_arg_count("d3dx9_43.dll", "D3DXPreprocessShader") == 6 &&
            trt_abi_arg_count("d3dx9_43.dll", "D3DXVec2TransformCoord") == 3,
        "run62: d3dx9_43 ABI");
  check(trt_abi_arg_count("rpcrt4.dll", "UuidCreate") == 1 &&
            trt_abi_arg_count("rpcrt4.dll", "UuidToStringW") == 2,
        "run62: rpcrt4 ABI");
  // SteamGameServer: the flat accessor returns the interface object, and
  // Init + the first vtable slots answer like a dedicated server.
  auto gs = resolve_fn<void*(TRT_GUEST_ABI*)(void)>(
      "steam_api64.dll", "SteamGameServer");
  check(gs != nullptr, "run62: SteamGameServer resolves");
  if (gs) {
    void* obj = gs();
    check(obj != nullptr, "run62: SteamGameServer returns an object");
    if (obj) {
      void** vt = *(void***)obj;
      auto init = resolve_fn<int(TRT_GUEST_ABI*)(u32, u16, u16, u16, int,
                                                 const char*)>(
          "steam_api64.dll", "SteamGameServer_Init");
      check(init != nullptr, "run62: SteamGameServer_Init resolves");
      if (init) {
        check(init(0, 27015, 27016, 27017, 3, "1.0.0.0") == 1,
              "run62: SteamGameServer_Init succeeds");
        auto get_id = reinterpret_cast<u64(TRT_GUEST_ABI*)(void*)>(vt[10]);
        auto secure = reinterpret_cast<int(TRT_GUEST_ABI*)(void*)>(vt[9]);
        auto pipe = resolve_fn<int(TRT_GUEST_ABI*)(void)>(
            "steam_api64.dll", "SteamGameServer_GetHSteamPipe");
        check(get_id(obj) != 0, "run62: ISteamGameServer GetSteamID is set");
        check(secure(obj) == 1,
              "run62: ISteamGameServer BSecure follows the init mode");
        check(pipe && pipe() != 0,
              "run62: ISteamGameServer GetHSteamPipe is set");
        auto shut = resolve_fn<void(TRT_GUEST_ABI*)(void)>(
            "steam_api64.dll", "SteamGameServer_Shutdown");
        if (shut) shut();
      }
    }
  }
  // rpcrt4: a real v4 UUID, and its string form.
  auto uuid_create = resolve_fn<int(TRT_STDCALL*)(void*)>(
      "rpcrt4.dll", "UuidCreate");
  auto uuid_str = resolve_fn<int(TRT_STDCALL*)(const void*, u16**)>(
      "rpcrt4.dll", "UuidToStringW");
  check(uuid_create != nullptr && uuid_str != nullptr,
        "run62: rpcrt4 UuidCreate/UuidToStringW resolve");
  if (uuid_create && uuid_str) {
    u8 g[16] = {};
    check(uuid_create(g) == 0, "run62: UuidCreate succeeds");
    // GUID struct: Data3 (time_hi_and_version) is a LE u16 in bytes 6-7,
    // so the version (top 4 bits of Data3) is byte 7's high nibble, not
    // byte 6's (the old generator set g[6] and the old UuidToStringW
    // printed raw bytes, so both were wrong the same way).
    check((g[7] >> 4) == 4 && (g[8] >> 6) == 2,
          "run62: UuidCreate mints a version-4 UUID");
    u16* s = nullptr;
    check(uuid_str(g, &s) == 0 && s != nullptr,
          "run62: UuidToStringW succeeds");
    if (s) {
      size_t len = 0;
      while (s[len]) ++len;
      check(len == 36 && s[8] == '-' && s[13] == '-' && s[18] == '-' &&
                s[23] == '-',
            "run62: UuidToStringW formats 8-4-4-4-12");
    }
  }
  // Steamworks_x64.dll flat helpers: honest answers, no crash.
  auto owns = resolve_fn<int(TRT_GUEST_ABI*)(u32, u32)>(
      "Steamworks_x64.dll", "steam_user_owns_dlc");
  check(owns != nullptr && owns(0, 0) == 0,
        "run62: steam_user_owns_dlc is honestly 0");
  auto lang = resolve_fn<const char*(TRT_GUEST_ABI*)(void)>(
      "Steamworks_x64.dll", "steam_current_game_language");
  check(lang != nullptr && lang() != nullptr &&
            strcmp(lang(), "english") == 0,
        "run62: steam_current_game_language is english");
  auto persona = resolve_fn<const char*(TRT_GUEST_ABI*)(void)>(
      "Steamworks_x64.dll", "steam_get_persona_name");
  check(persona != nullptr && persona() != nullptr && persona()[0] != 0,
        "run62: steam_get_persona_name is non-empty");
}

// run 63: Pikuniku (Unity Mono self-exit — the flat
// SteamAPI_ISteamClient_GetISteamUnifiedMessages export was missing) +
// Geometry Dash (4 MSVCP140 64-bit iostream symbols missing from
// k_msvcp140_fns).
static void test_batch63_pikuniku_gd() {
  // ---- Pikuniku: flat vs vtable consistency for UnifiedMessages ----
  auto um = resolve_fn<void*(TRT_GUEST_ABI*)(void*, int, int, const char*)>(
      "steam_api64.dll", "SteamAPI_ISteamClient_GetISteamUnifiedMessages");
  check(um != nullptr, "run63: flat GetISteamUnifiedMessages resolves");
  auto steam_client = resolve_fn<void*(TRT_GUEST_ABI*)(void)>(
      "steam_api64.dll", "SteamClient");
  void* self = steam_client ? steam_client() : nullptr;
  check(self != nullptr, "run63: SteamClient returns the client object");
  if (um) {
    void* flat = um(self, 1, 1, "SteamUnifiedMessages001");
    check(flat != nullptr,
          "run63: flat GetISteamUnifiedMessages returns an interface");
    if (self) {
      void** vt = *(void***)self;
      auto getter = reinterpret_cast<void*(TRT_GUEST_ABI*)(void*, int, int,
                                                           const char*)>(
          vt[25]);  // SDK 1.62 slot 25 is GetISteamController; UnifiedMessages was removed
      void* via_vtable = getter(self, 1, 1, "SteamUnifiedMessages001");
      check(via_vtable != nullptr && flat != via_vtable,
            "run63: legacy flat UnifiedMessages remains, SDK slot 25 is Controller");
    }
  }

  // ---- Geometry Dash: the 4 remaining msvcp140 iostream symbols ----
  static const char* const k_gd_syms[] = {
      "??Bios_base@std@@QEBA_NXZ",
      "?snextc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ",
      "?_Ipfx@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA_N_N@Z",
      "?_Init@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXPEAPEAD0PEAH001@Z",
  };
  for (const char* s : k_gd_syms) {
    char lbl[160];
    snprintf(lbl, sizeof(lbl), "run63: msvcp140 resolves %s", s);
    check(resolve_fn<void*>("msvcp140.dll", s) != nullptr, lbl);
  }

  // ios_base::operator bool: null self converts to 0 (unlike fail()).
  auto op_bool = resolve_fn<u8(TRT_GUEST_ABI*)(void*)>(
      "msvcp140.dll", "??Bios_base@std@@QEBA_NXZ");
  check(op_bool != nullptr && op_bool(nullptr) == 0,
        "run63: ios_base::operator bool(null self) is 0");

  // basic_streambuf::_Init: run it on a constructed streambuf with all six
  // areas null (the ctor helper pattern from test_wineport_msvcp140) — it
  // must not crash.
  auto sb_ctor = resolve_fn<void*(TRT_GUEST_ABI*)(void*)>(
      "msvcp140.dll", "??0?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAA@XZ");
  auto sb_init = resolve_fn<void(TRT_GUEST_ABI*)(void*, char**, char**, int*,
                                                 char**, char**, int*)>(
      "msvcp140.dll",
      "?_Init@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXPEAPEAD0PEAH001@Z");
  check(sb_ctor != nullptr && sb_init != nullptr,
        "run63: streambuf ctor + _Init resolve");
  if (sb_ctor && sb_init) {
    alignas(8) u8 sb_mem[128]{};
    const bool ctor_ok = sb_ctor(sb_mem) == sb_mem;
    check(ctor_ok, "run63: streambuf ctor returns self");
    if (ctor_ok) {
      sb_init(sb_mem, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
      check(true, "run63: streambuf::_Init with null areas does not crash");
    }
  }
}

static void test_batch67_crt_d3dx() {
  check(trt_resolve_export("msvcr100.dll", "??3@YAXPEAX@Z", 0) != nullptr,
        "batch6: msvcr100 operator delete resolves");
  check(trt_resolve_export("msvcr100.dll", "?terminate@@YAXXZ", 0) != nullptr,
        "batch6: msvcr100 terminate resolves");
  check(trt_resolve_export("msvcr100.dll", "_wassert", 0) != nullptr,
        "batch6: msvcr100 _wassert resolves");
  check(trt_resolve_export("vcruntime140.dll", "__intrinsic_setjmp", 0) !=
            nullptr,
        "batch6: vcruntime __intrinsic_setjmp resolves");
  auto set_pc = resolve_fn<void*(TRT_GUEST_ABI*)(void*)>(
      "vcruntime140.dll", "_set_purecall_handler");
  check(set_pc != nullptr, "batch6: _set_purecall_handler resolves");
  if (set_pc) {
    void* dummy = (void*)(uintptr_t)0x1234;
    check(set_pc(dummy) == nullptr && set_pc(nullptr) == dummy,
          "batch6: _set_purecall_handler stores and returns the previous");
  }
  check(trt_resolve_export("vcruntime140.dll", "set_unexpected", 0) != nullptr,
        "batch6: vcruntime set_unexpected resolves");
  // d3dx9_29: the module itself plus the seven named functions
  auto lookat = resolve_fn<void(TRT_GUEST_ABI*)(float*, const float*,
                                                const float*, const float*)>(
      "d3dx9_29.dll", "D3DXMatrixLookAtRH");
  check(lookat != nullptr, "batch7: d3dx9_29!D3DXMatrixLookAtRH resolves");
  if (lookat) {
    const float eye[4] = {0, 0, -5, 0}, at[4] = {0, 0, 0, 0},
                up[4] = {0, 1, 0, 0};
    float m[16];
    lookat(m, eye, at, up);
    check(m[0] == -1.0f && m[5] == 1.0f && m[10] == -1.0f && m[14] == -5.0f,
          "batch7: LookAtRH matches the D3DX formula");
  }
  auto rotax = resolve_fn<void(TRT_GUEST_ABI*)(float*, const float*, float)>(
      "d3dx9_29.dll", "D3DXMatrixRotationAxis");
  check(rotax != nullptr, "batch7: D3DXMatrixRotationAxis resolves");
  if (rotax) {
    const float z[4] = {0, 0, 1, 0};
    float m[16];
    rotax(m, z, 1.5707963f);
    check(m[0] > -0.001f && m[0] < 0.001f && m[1] > 0.999f && m[4] < -0.999f,
          "batch7: RotationAxis quarter-turn about Z");
  }
  auto decl = resolve_fn<i32(TRT_GUEST_ABI*)(u32, void*)>(
      "d3dx9_29.dll", "D3DXDeclaratorFromFVF");
  check(decl != nullptr, "batch7: D3DXDeclaratorFromFVF resolves");
  if (decl) {
    struct elem {
      u16 stream;
      u16 offset;
      u8 type;
      u8 method;
      u8 usage;
      u8 index;
    };
    elem d[8];
    memset(d, 0, sizeof(d));
    // XYZ | NORMAL | TEX1 = 0x002 | 0x010 | 0x100
    check(decl(0x112, d) == 0, "batch7: DeclaratorFromFVF succeeds");
    check(d[0].usage == 0 && d[0].type == 2 && d[0].offset == 0 &&
              d[1].usage == 3 && d[1].type == 2 && d[1].offset == 12 &&
              d[2].usage == 5 && d[2].type == 1 && d[2].offset == 24 &&
              d[3].stream == 0xFF && d[3].type == 17,
          "batch7: FVF expansion layout is correct");
  }
  check(trt_resolve_export("d3dx9_29.dll", "D3DXMatrixTransformation2D", 0) !=
            nullptr,
        "batch7: D3DXMatrixTransformation2D resolves");
  check(trt_resolve_export("d3dx9_29.dll", "D3DXPlaneFromPoints", 0) != nullptr,
        "batch7: D3DXPlaneFromPoints resolves");
  check(trt_resolve_export("d3dx9_29.dll", "D3DXVec3TransformNormal", 0) !=
            nullptr,
        "batch7: D3DXVec3TransformNormal resolves");
  check(trt_resolve_export("d3dx9_29.dll", "D3DXDisassembleShader", 0) !=
            nullptr,
        "batch7: D3DXDisassembleShader resolves");
}

static void test_geometry_dash_crt() {
  static const char* const k_vcr_syms[] = {
      "__C_specific_handler",
      "__intrinsic_setjmp",
      "__std_terminate",
      "__std_exception_copy",
      "__std_exception_destroy",
      "__std_type_info_name",
      "__current_exception",
      "__current_exception_context",
  };
  for (const char* sym : k_vcr_syms) {
    check(resolve_fn<void*>("VCRUNTIME140.dll", sym) != nullptr, sym);
  }
  check(resolve_fn<void*>("VCRUNTIME140_1.dll", "__CxxFrameHandler4") != nullptr,
        "__CxxFrameHandler4");

  static const char* const k_msvcp_syms[] = {
      "??0?$basic_ios@DU?$char_traits@D@std@@@std@@IEAA@XZ",
      "??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@std@@@Z",
      "??0?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@std@@@Z",
      "??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@std@@@Z",
      "??1?$basic_ios@DU?$char_traits@D@std@@@std@@UEAA@XZ",
      "??1?$basic_iostream@DU?$char_traits@D@std@@@std@@UEAA@XZ",
      "??1?$basic_istream@DU?$char_traits@D@std@@@std@@UEAA@XZ",
      "??1?$basic_ostream@DU?$char_traits@D@std@@@std@@UEAA@XZ",
      "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@M@Z",
      "?_Fiopen@std@@YAPEAU_iobuf@@PEBDHH@Z",
      "?_Gnavail@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBA_JXZ",
      "?_Gndec@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAPEADXZ",
      "?_Gninc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAPEADXZ",
      "?_Init@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXXZ",
      "?_Lock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UEAAXXZ",
      "?_Osfx@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAXXZ",
      "?_Pnavail@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBA_JXZ",
      "?_Pninc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAPEADXZ",
      "?_Unlock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UEAAXXZ",
      "?_Xbad_function_call@std@@YAXXZ",
      "?eback@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBAPEADXZ",
      "?egptr@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBAPEADXZ",
      "?epptr@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBAPEADXZ",
      "?fill@?$basic_ios@DU?$char_traits@D@std@@@std@@QEBADXZ",
      "?flush@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@XZ",
      "?gbump@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXH@Z",
      "?getloc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEBA?AVlocale@2@XZ",
      "?gptr@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBAPEADXZ",
      "?pbase@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBAPEADXZ",
      "?pbump@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXH@Z",
      "?pptr@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBAPEADXZ",
      "?rdbuf@?$basic_ios@DU?$char_traits@D@std@@@std@@QEBAPEAV?$basic_streambuf@DU?$char_traits@D@std@@@std@@XZ",
      "?sbumpc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ",
      "?setbuf@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAPEAV12@PEAD_J@Z",
      "?setg@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXPEAD00@Z",
      "?setp@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXPEAD00@Z",
      "?setp@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXPEAD0@Z",
      "?setstate@?$basic_ios@DU?$char_traits@D@std@@@std@@QEAAXH_N@Z",
      "?sgetc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ",
      "?showmanyc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JXZ",
      "?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHD@Z",
      "?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAA_JPEBD_J@Z",
      "?tie@?$basic_ios@DU?$char_traits@D@std@@@std@@QEBAPEAV?$basic_ostream@DU?$char_traits@D@std@@@std@@XZ",
      "?xsgetn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JPEAD_J@Z",
      "?xsputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JPEBD_J@Z",
      "_Cnd_broadcast",
      "_Cnd_signal",
      "_Cnd_wait",
      "_Cnd_init_in_situ",
      "_Cnd_destroy_in_situ",
      "_Cnd_timedwait",
  };
  for (const char* sym : k_msvcp_syms) {
    check(resolve_fn<void*>("MSVCP140.dll", sym) != nullptr, sym);
  }

  // Functional checks against real buffer-backed PE64 iostream objects
  alignas(8) u8 gd_sb[128]{};
  alignas(8) u8 gd_os[128]{};
  char gd_wbuf[32]{};
  auto sb_ctor = resolve_fn<void*(TRT_GUEST_ABI*)(void*)>(
      "MSVCP140.dll", "??0?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAA@XZ");
  auto sb_dtor = resolve_fn<void*(TRT_GUEST_ABI*)(void*)>(
      "MSVCP140.dll", "??1?$basic_streambuf@DU?$char_traits@D@std@@@std@@UEAA@XZ");
  auto sb_setp = resolve_fn<void(TRT_GUEST_ABI*)(void*, char*, char*)>(
      "MSVCP140.dll", "?setp@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXPEAD0@Z");
  auto os_ctor = resolve_fn<void*(TRT_GUEST_ABI*)(void*, void*)>(
      "MSVCP140.dll", "??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@std@@@Z");
  auto ios_ctor = resolve_fn<void*(TRT_GUEST_ABI*)(void*)>(
      "MSVCP140.dll", "??0?$basic_ios@DU?$char_traits@D@std@@@std@@IEAA@XZ");
  auto ios_dtor = resolve_fn<void*(TRT_GUEST_ABI*)(void*)>(
      "MSVCP140.dll", "??1?$basic_ios@DU?$char_traits@D@std@@@std@@UEAA@XZ");
  check(sb_ctor && sb_ctor(gd_sb) == gd_sb, "gd_sb_ctor");
  if (sb_setp) sb_setp(gd_sb, gd_wbuf, gd_wbuf + sizeof(gd_wbuf));
  check(os_ctor && os_ctor(gd_os, gd_sb) == gd_os, "gd_os_ctor");
  alignas(8) u8 gd_ios_only[128]{};
  check(ios_ctor && ios_ctor(gd_ios_only) == gd_ios_only, "gd_ctor_returns_this");
  check(ios_dtor && ios_dtor(gd_ios_only) == gd_ios_only, "gd_dtor_returns_this");

  auto seh = resolve_fn<int(TRT_GUEST_ABI*)(void*, void*, void*, void*)>(
      "VCRUNTIME140.dll", "__C_specific_handler");
  auto cxx4 = resolve_fn<int(TRT_GUEST_ABI*)(void*, void*, void*, void*)>(
      "VCRUNTIME140_1.dll", "__CxxFrameHandler4");
  check(seh && seh(nullptr, nullptr, nullptr, nullptr) == 0,
        "gd_C_specific_handler");
  check(cxx4 && cxx4(nullptr, nullptr, nullptr, nullptr) == 0,
        "gd_CxxFrameHandler4");

  auto cur_exc = resolve_fn<void*(TRT_GUEST_ABI*)(void)>(
      "VCRUNTIME140.dll", "__current_exception");
  auto cur_ctx = resolve_fn<void*(TRT_GUEST_ABI*)(void)>(
      "VCRUNTIME140.dll", "__current_exception_context");
  check(cur_exc && cur_exc() == nullptr, "gd_current_exception_null");
  check(cur_ctx && cur_ctx() == nullptr, "gd_current_exception_context_null");

  struct {
    u64 pad;
    char name[16];
  } fake_ti = {0, ".?AVFoo@@"};
  auto ti_name = resolve_fn<const char*(TRT_GUEST_ABI*)(const void*)>(
      "VCRUNTIME140.dll", "__std_type_info_name");
  check(ti_name && ti_name(&fake_ti) == fake_ti.name, "gd_type_info_name");

  auto sputn = resolve_fn<i64(TRT_GUEST_ABI*)(void*, const char*, i64)>(
      "MSVCP140.dll", "?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAA_JPEBD_J@Z");
  auto sputc = resolve_fn<int(TRT_GUEST_ABI*)(void*, char)>(
      "MSVCP140.dll", "?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHD@Z");
  auto sgetc = resolve_fn<int(TRT_GUEST_ABI*)(void*)>(
      "MSVCP140.dll", "?sgetc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ");
  auto sbumpc = resolve_fn<int(TRT_GUEST_ABI*)(void*)>(
      "MSVCP140.dll", "?sbumpc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ");
  auto xsgetn = resolve_fn<i64(TRT_GUEST_ABI*)(void*, char*, i64)>(
      "MSVCP140.dll", "?xsgetn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JPEAD_J@Z");
  auto showmanyc = resolve_fn<i64(TRT_GUEST_ABI*)(void*)>(
      "MSVCP140.dll", "?showmanyc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JXZ");
  check(sputn && sputn(gd_sb, "abc", 3) == 3, "gd_sputn");
  check(sputc && sputc(gd_sb, 'Z') == 'Z', "gd_sputc");
  check(sgetc && sgetc(gd_sb) == -1, "gd_sgetc");
  check(sbumpc && sbumpc(gd_sb) == -1, "gd_sbumpc");
  check(xsgetn && xsgetn(gd_sb, nullptr, 4) == 0, "gd_xsgetn");
  check(showmanyc && showmanyc(gd_sb) == 0, "gd_showmanyc");

  auto flush = resolve_fn<void*(TRT_GUEST_ABI*)(void*)>(
      "MSVCP140.dll", "?flush@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@XZ");
  auto pnavail = resolve_fn<i64(TRT_GUEST_ABI*)(void*)>(
      "MSVCP140.dll", "?_Pnavail@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBA_JXZ");
  auto gnavail = resolve_fn<i64(TRT_GUEST_ABI*)(void*)>(
      "MSVCP140.dll", "?_Gnavail@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBA_JXZ");
  auto fill = resolve_fn<char(TRT_GUEST_ABI*)(void*)>(
      "MSVCP140.dll", "?fill@?$basic_ios@DU?$char_traits@D@std@@@std@@QEBADXZ");
  check(flush && flush(gd_os) == gd_os, "gd_flush");
  check(pnavail && pnavail(gd_sb) == (i64)(sizeof(gd_wbuf) - 4), "gd_pnavail");
  check(gnavail && gnavail(gd_sb) == 0, "gd_gnavail");
  check(fill && fill(gd_os + 16) == ' ', "gd_fill");
  if (ios_dtor) ios_dtor(gd_os + 16);
  if (sb_dtor) sb_dtor(gd_sb);

  auto cnd_init = resolve_fn<void(TRT_GUEST_ABI*)(void*)>(
      "MSVCP140.dll", "_Cnd_init_in_situ");
  auto cnd_destroy = resolve_fn<void(TRT_GUEST_ABI*)(void*)>(
      "MSVCP140.dll", "_Cnd_destroy_in_situ");
  auto cnd_b = resolve_fn<int(TRT_GUEST_ABI*)(void*)>(
      "MSVCP140.dll", "_Cnd_broadcast");
  auto cnd_s = resolve_fn<int(TRT_GUEST_ABI*)(void*)>(
      "MSVCP140.dll", "_Cnd_signal");
  auto cnd_w = resolve_fn<int(TRT_GUEST_ABI*)(void*, void*)>(
      "MSVCP140.dll", "_Cnd_wait");
  alignas(8) u8 gd_cnd[80]{};
  check(cnd_b && cnd_b(nullptr) != 0, "gd_cnd_broadcast_null_err");
  check(cnd_s && cnd_s(nullptr) != 0, "gd_cnd_signal_null_err");
  check(cnd_w && cnd_w(nullptr, nullptr) != 0, "gd_cnd_wait_null_err");
  if (cnd_init && cnd_destroy && cnd_s && cnd_b) {
    cnd_init(gd_cnd);
    check(cnd_s(gd_cnd) == 0, "gd_cnd_signal");
    check(cnd_b(gd_cnd) == 0, "gd_cnd_broadcast");
    cnd_destroy(gd_cnd);
  } else {
    check(false, "gd_cnd_init_destroy_present");
  }

  auto fiopen = resolve_fn<void*(TRT_GUEST_ABI*)(const char*, i32, i32)>(
      "MSVCP140.dll", "?_Fiopen@std@@YAPEAU_iobuf@@PEBDHH@Z");
  check(fiopen && fiopen("/nonexistent_gd_test_path_xyz", 0, 0) == nullptr,
        "gd_fiopen_nonexistent");
}

// Wine-port regression: VS2005/2010/2013 CRT gap set (msvcr80/100/120 +
// msvcrt __p__*). PE64 = bridge-table resolution; PE32 = trap-lane dispatch
// (x86_special_crt_fileio). Proving games: Monaco (msvcr100 file IO),
// POSTAL 2 (msvcr120), Worms Crazy Golf (msvcr80), Slay the Spire (msvcr100).
static void test_versioned_secure_crt() {
  using Format = i32(TRT_GUEST_ABI*)(char*, u64, u64, const char*, const u64*);
  using Copy = i32(TRT_GUEST_ABI*)(char*, u64, const char*);
  using CopyN = i32(TRT_GUEST_ABI*)(char*, u64, const char*, u64);
  using Errno = i32*(TRT_GUEST_ABI*)();
  for (const char* module : {"msvcrt.dll", "msvcr100.dll", "msvcr120.dll"}) {
    auto format = resolve_fn<Format>(module, "_vsnprintf_s");
    auto copy = resolve_fn<Copy>(module, "strcpy_s");
    auto copy_n = resolve_fn<CopyN>(module, "strncpy_s");
    auto guest_errno = resolve_fn<Errno>(module, "_errno");
    check(format && copy && copy_n && guest_errno, "secure CRT exports resolve");
    if (format && guest_errno) {
      char out[6] = {};
      out[5] = '!';
      u64 args[] = {12345};
      *guest_errno() = 0;
      check(format(out, 4, ~u64(0), "%u", args) == -1 &&
                strcmp(out, "123") == 0 && out[5] == '!' && *guest_errno() == 0,
            "_vsnprintf_s _TRUNCATE terminates and preserves errno");
      check(format(out, 4, 2, "%u", args) == -1 && strcmp(out, "12") == 0,
            "_vsnprintf_s count limits output");
      check(format(out, 5, 8, "%u", args) == -1 && !out[0] &&
                *guest_errno() == ERANGE && out[5] == '!',
            "_vsnprintf_s insufficient buffer clears output");
      check(format(out, 6, 5, "%u", args) == 5 && strcmp(out, "12345") == 0,
            "_vsnprintf_s fits text and terminator");
      check(format(out, 6, 5, "%n", args) == -1 && !out[0] &&
                *guest_errno() == EINVAL,
            "_vsnprintf_s rejects percent-n");
    }
    if (copy && copy_n) {
      char out[5] = {'!', '!', '!', '!', '!'};
      check(copy(out, 4, "abc") == 0 && strcmp(out, "abc") == 0 && out[4] == '!',
            "strcpy_s copies and terminates");
      check(copy(out, 4, nullptr) == EINVAL && !out[0], "strcpy_s clears on null source");
      check(copy_n(out, 4, "hello", ~u64(0)) == 80 && strcmp(out, "hel") == 0 &&
                out[4] == '!', "strncpy_s truncates with STRUNCATE");
      check(copy_n(out, 4, "hello", 4) == ERANGE && !out[0],
            "strncpy_s clears on range error");
      check(copy_n(out, 4, "hello", 2) == 0 && strcmp(out, "he") == 0,
            "strncpy_s terminates at count");
    }
  }

  x86_context ctx{};
  x86_cpu_init(&ctx);
  check(x86_mem_commit(&ctx, 0x10000, 0x10000) == 0, "secure CRT guest memory");
  constexpr u32 dst = 0x11000, text = 0x12000, args = 0x13000, fmt = 0x14000;
  ctx.regs.esp = 0x1F000;
  memcpy(ctx.mem.base + text, "hello", 6);
  memcpy(ctx.mem.base + fmt, "%I64u:%s", 9);
  x86_mem_write32(&ctx, args, 5);
  x86_mem_write32(&ctx, args + 4, 1);
  x86_mem_write32(&ctx, args + 8, text);
  for (const char* module : {"msvcr100.dll", "msvcr120.dll"}) {
    auto call = [&](const char* name, std::initializer_list<u32> values) {
      u32 pos = ctx.regs.esp + 4;
      for (u32 v : values) {
        x86_mem_write32(&ctx, pos, v);
        pos += 4;
      }
      int nargs = 0, cdecl = 0;
      const u32 result = x86_dispatch_import(&ctx, -1, module, name, &nargs, &cdecl);
      check(nargs == static_cast<int>(values.size()) && cdecl, "secure CRT x86 cdecl arity");
      return result;
    };
    check(call("_vsnprintf_s", {dst, 32, 31, fmt, args}) == 16u &&
              strcmp(reinterpret_cast<char*>(ctx.mem.base + dst), "4294967301:hello") == 0,
          "PE32 _vsnprintf_s reads mixed-width va_list");
    check(call("_vsnprintf_s", {dst, 4, ~u32(0), fmt, args}) == ~u32(0) &&
              strcmp(reinterpret_cast<char*>(ctx.mem.base + dst), "429") == 0,
          "PE32 _vsnprintf_s honors _TRUNCATE");
    check(call("strncpy_s", {dst, 4, text, ~u32(0)}) == 80u &&
              strcmp(reinterpret_cast<char*>(ctx.mem.base + dst), "hel") == 0,
          "PE32 strncpy_s uses 32-bit _TRUNCATE");
    check(call("strcpy_s", {dst, 4, text}) == ERANGE && !ctx.mem.base[dst],
          "PE32 strcpy_s signals insufficient buffer");
  }
  // Exercise the actual LoadLibrary/GetProcAddress trap path. The engine
  // must resolve a guest CRT export into a PE32 trap rather than a host VA.
  constexpr u32 name_va = 0x15000;
  constexpr u32 symbol_va = 0x16000;
  memcpy(ctx.mem.base + name_va, "msvcr100.dll", sizeof("msvcr100.dll"));
  memcpy(ctx.mem.base + symbol_va, "_vsnprintf_s", sizeof("_vsnprintf_s"));
  x86_mem_write32(&ctx, ctx.regs.esp + 4, name_va);
  int nargs = 0, cdecl = 0;
  const u32 module = x86_dispatch_import(&ctx, -1, "kernel32.dll", "LoadLibraryA", &nargs, &cdecl);
  x86_mem_write32(&ctx, ctx.regs.esp + 4, module);
  x86_mem_write32(&ctx, ctx.regs.esp + 8, symbol_va);
  const u32 proc = x86_dispatch_import(&ctx, -1, "kernel32.dll", "GetProcAddress", &nargs, &cdecl);
  check(module && trt_pe32_is_trap(proc), "PE32 GetProcAddress resolves VC10 secure formatting");
  if (trt_pe32_is_trap(proc)) {
    const int slot = int((proc - TRT_PE32_TRAP_BASE) >> 2);
    x86_mem_write32(&ctx, ctx.regs.esp + 4, dst);
    x86_mem_write32(&ctx, ctx.regs.esp + 8, 4);
    x86_mem_write32(&ctx, ctx.regs.esp + 12, UINT32_MAX);
    x86_mem_write32(&ctx, ctx.regs.esp + 16, fmt);
    x86_mem_write32(&ctx, ctx.regs.esp + 20, args);
    check(x86_dispatch_import(&ctx, slot, "msvcr100.dll", "_vsnprintf_s", &nargs, &cdecl) ==
              UINT32_MAX && strcmp(reinterpret_cast<char*>(ctx.mem.base + dst), "429") == 0,
          "PE32 dynamic VC10 formatting trap uses the guest va_list");
  }
  x86_cpu_reset(&ctx);
}

static void test_versioned_crt_streams() {
  char directory[] = "/tmp/tiramisu-crt-streams-XXXXXX";
  const bool has_directory = mkdtemp(directory) != nullptr;
  check(has_directory, "create CRT stream fixture directory");
  if (!has_directory) return;
  trt_vfs_mount("Y:", directory);
  constexpr char path[] = "Y:\\seek-test.txt";
  const std::string host_path = std::string(directory) + "/seek-test.txt";
  using Open = i32(TRT_GUEST_ABI*)(void**, const char*, const char*);
  using Read = u64(TRT_GUEST_ABI*)(void*, u64, u64, void*);
  using Write = u64(TRT_GUEST_ABI*)(const void*, u64, u64, void*);
  using Query = i32(TRT_GUEST_ABI*)(void*);
  using Clear = void(TRT_GUEST_ABI*)(void*);
  using Seek = i32(TRT_GUEST_ABI*)(void*, i32, i32);
  for (const char* module : {"msvcr100.dll", "msvcr120.dll"}) {
    auto open = resolve_fn<Open>(module, "fopen_s");
    auto write = resolve_fn<Write>(module, "fwrite");
    auto read = resolve_fn<Read>(module, "fread");
    auto tell = resolve_fn<Query>(module, "ftell");
    auto eof = resolve_fn<Query>(module, "feof");
    auto error = resolve_fn<Query>(module, "ferror");
    auto clear = resolve_fn<Clear>(module, "clearerr");
    auto close = resolve_fn<Query>(module, "fclose");
    auto seek = resolve_fn<Seek>(module, "fseek");
    const bool resolved = open && write && read && tell && eof && error && clear && close && seek;
    check(resolved, "versioned CRT stdio exports resolve");
    if (!resolved) continue;
    void* file = nullptr;
    const i32 result = open(&file, path, "w+b");
    const bool opened = result == 0 && file;
    if (!opened) fprintf(stderr, "CRT stream fixture %s fopen_s returned %d\n", module, result);
    check(opened, "PE64 fopen_s creates VFS file");
    if (!opened) continue;
    char buffer[8] = "abcdef";
    check(write(buffer, 2, 3, file) == 3 && tell(file) == 6, "PE64 fwrite and ftell");
    check(seek(file, 0, SEEK_SET) == 0, "PE64 fseek");
    memset(buffer, 0, sizeof(buffer));
    check(read(buffer, 1, sizeof(buffer), file) == 6 && strcmp(buffer, "abcdef") == 0 &&
              eof(file) && !error(file), "PE64 fread sets EOF");
    clear(file);
    check(!eof(file) && !error(file), "PE64 clearerr resets EOF");
    check(close(file) == 0, "PE64 closes the stream");
    check(open(&file, path, "q") == EINVAL && !file, "PE64 fopen_s clears out on failure");
  }
  remove(host_path.c_str());

  x86_context ctx{};
  x86_cpu_init(&ctx);
  const bool allocated = x86_mem_commit(&ctx, 0x10000, 0x10000) == 0;
  check(allocated, "versioned CRT stdio guest memory");
  if (!allocated) {
    rmdir(directory);
    return;
  }
  constexpr u32 filename = 0x11000, mode = 0x12000, output = 0x13000, data = 0x14000;
  ctx.regs.esp = 0x1F000;
  memcpy(ctx.mem.base + filename, path, sizeof(path));
  memcpy(ctx.mem.base + mode, "w+b", 4);
  for (const char* module : {"msvcr100.dll", "msvcr120.dll"}) {
    auto call = [&](const char* name, std::initializer_list<u32> values) {
      u32 pos = ctx.regs.esp + 4;
      for (u32 value : values) {
        x86_mem_write32(&ctx, pos, value);
        pos += 4;
      }
      int nargs = 0, cdecl = 0;
      return x86_dispatch_import(&ctx, -1, module, name, &nargs, &cdecl);
    };
    const u32 result = call("fopen_s", {output, filename, mode});
    if (result) fprintf(stderr, "PE32 CRT stream fixture %s fopen_s returned %u\n", module, result);
    check(result == 0 && x86_mem_read32(&ctx, output) != 0,
          "PE32 fopen_s returns a guest FILE");
    const u32 file = x86_mem_read32(&ctx, output);
    if (!file) continue;
    memcpy(ctx.mem.base + data, "abcdef", 6);
    check(call("fwrite", {data, 2, 3, file}) == 3 && call("ftell", {file}) == 6,
          "PE32 fwrite and ftell");
    check(call("fseek", {file, 0, SEEK_SET}) == 0, "PE32 fseek");
    memset(ctx.mem.base + data, 0, 8);
    check(call("fread", {data, 1, 8, file}) == 6 &&
              memcmp(ctx.mem.base + data, "abcdef", 6) == 0 &&
              call("feof", {file}) && !call("ferror", {file}), "PE32 fread sets EOF");
    call("clearerr", {file});
    check(!call("feof", {file}) && !call("ferror", {file}), "PE32 clearerr resets EOF");
    check(call("fclose", {file}) == 0 && call("fclose", {file}) == UINT32_MAX,
          "PE32 closes and invalidates the stream");
    check(call("fopen_s", {output, filename, 0}) == EINVAL &&
              x86_mem_read32(&ctx, output) == 0, "PE32 fopen_s clears out on failure");
  }
  x86_cpu_reset(&ctx);
  remove(host_path.c_str());
  rmdir(directory);
}

static void test_vcruntime_type_identity() {
  using Hash = u64(TRT_GUEST_ABI*)(const void*);
  using Compare = int(TRT_GUEST_ABI*)(const void*, const void*);
  auto hash = resolve_fn<Hash>("vcruntime140.dll", "__std_type_info_hash");
  auto compare = resolve_fn<Compare>("vcruntime140.dll", "__std_type_info_compare");
  struct Type { u64 unused; char name[1100]; };
  Type a{0, ".?AVWidget@@"}, b{};
  strcpy(b.name, "!?AVWidget@@");
  check(hash && hash(&a) == 0x938ee6b2c2c2fd93ull, "Win64 folded RTTI hash matches fixed Wine vector");
  check(compare && compare(&a, &b) == 0, "Win64 type identity skips the decoration prefix");
  memset(a.name, 'A', sizeof(a.name)-1);
  b = a;
  b.name[1050] = 'B';
  check(hash && hash(&a) != hash(&b), "RTTI hashes full names beyond 1024 characters");

  x86_context ctx{};
  x86_cpu_init(&ctx);
  constexpr u32 left = 0x11ffc, right = 0x13ffc;
  check(x86_mem_commit(&ctx, 0x10000, 0x10000) == 0, "PE32 RTTI fixture");
  ctx.regs.esp = 0x1f000;
  strcpy(reinterpret_cast<char*>(ctx.mem.base + left + 4), ".?AVWidget@@");
  strcpy(reinterpret_cast<char*>(ctx.mem.base + right + 4), "!?AVWidget@@");
  x86_mem_write32(&ctx, ctx.regs.esp + 4, left);
  x86_mem_write32(&ctx, ctx.regs.esp + 8, right);
  int nargs, cdecl;
  check(x86_dispatch_import(&ctx, -1, "vcruntime140", "__std_type_info_hash", &nargs, &cdecl) ==
        0xbcb4e5c1u, "PE32 RTTI hash uses the 32-bit FNV basis");
  check(x86_dispatch_import(&ctx, -1, "vcruntime140", "__std_type_info_compare", &nargs, &cdecl) ==
        0, "PE32 RTTI compares guest names across pages");
  x86_mem_write8(&ctx, right + 6, 'Z');
  check(static_cast<i32>(x86_dispatch_import(&ctx, -1, "vcruntime140", "__std_type_info_compare",
        &nargs, &cdecl)) < 0, "PE32 RTTI orders differing mangled names");
  x86_cpu_reset(&ctx);
}

static void test_vcruntime_exception_message() {
  struct Message { const char* what; u8 owned; };
  using Copy = void(TRT_GUEST_ABI*)(const Message*, Message*);
  using Destroy = void(TRT_GUEST_ABI*)(Message*);
  auto copy = resolve_fn<Copy>("vcruntime140.dll", "__std_exception_copy");
  auto destroy = resolve_fn<Destroy>("vcruntime140.dll", "__std_exception_destroy");
  std::string text(5000, 'q');
  text.back() = '!';
  check(copy && destroy, "VCRuntime exception message pair resolves");
  if (copy && destroy) {
    for (const Message source : {Message{text.c_str(), 1}, Message{text.c_str(), 0},
                                 Message{nullptr, 1}}) {
      Message dst{nullptr, 0};
      copy(&source, &dst);
      const bool owns = source.owned && source.what;
      check(dst.owned == owns && (owns ? dst.what && dst.what != source.what &&
            strcmp(dst.what, source.what) == 0 : dst.what == source.what),
            "Win64 exception copy respects message ownership and full length");
      destroy(&dst);
      check(!dst.what && !dst.owned, "Win64 exception destroy clears the message");
    }
  }
  x86_context ctx{};
  x86_cpu_init(&ctx);
  constexpr u32 src = 0x11000, dst = 0x12000, msg = 0x13f00;
  check(x86_mem_commit(&ctx, 0x10000, 0x10000) == 0, "PE32 exception message fixture");
  ctx.regs.esp = 0x1e000;
  memcpy(ctx.mem.base + msg, text.c_str(), text.size() + 1);
  int nargs, cdecl;
  for (unsigned kind = 0; kind < 3; ++kind) {
    const bool owns = kind == 0;
    u32 address = kind == 2 ? 0 : msg;
    x86_mem_write32(&ctx, src, address);
    x86_mem_write8(&ctx, src + 4, kind != 1);
    x86_mem_write32(&ctx, ctx.regs.esp + 4, src);
    x86_mem_write32(&ctx, ctx.regs.esp + 8, dst);
    x86_dispatch_import(&ctx, -1, "vcruntime140", "__std_exception_copy", &nargs, &cdecl);
    const u32 result = x86_mem_read32(&ctx, dst);
    check(x86_mem_read8(&ctx, dst + 4) == owns && (owns ?
          result && result != address && x86_span_mapped(&ctx, result, text.size()+1) &&
          memcmp(ctx.mem.base + result, text.c_str(), text.size()+1) == 0 : result == address),
          "PE32 exception copy preserves cross-page messages and normalizes null ownership");
    x86_mem_write32(&ctx, ctx.regs.esp + 4, dst);
    x86_dispatch_import(&ctx, -1, "vcruntime140", "__std_exception_destroy", &nargs, &cdecl);
    check(!x86_mem_read32(&ctx, dst) && !x86_mem_read8(&ctx, dst+4) &&
          x86_mem_read8(&ctx, msg) == 'q', "PE32 destruction resets fields and preserves source");
  }
  x86_cpu_reset(&ctx);
}

static void test_vc10_exception_imports() {
  x86_context ctx{};
  x86_cpu_init(&ctx);
  constexpr u32 stack = 0x11000, name = 0x12000, ref = 0x12100, message = 0x13ffe;
  constexpr u32 source = 0x15000, target = 0x15020, borrowed = 0x15040;
  check(x86_mem_commit(&ctx, 0x10000, 0x10000) == 0, "VC10 exception guest fixture");
  ctx.regs.esp = stack;
  memcpy(ctx.mem.base + message, "cross-page", sizeof("cross-page"));
  x86_mem_write32(&ctx, ref, message);

  int nargs = 0, cdecl = 0;
  strcpy(reinterpret_cast<char*>(ctx.mem.base + name), "msvcr100.dll");
  x86_mem_write32(&ctx, stack + 4, name);
  const u32 module = x86_dispatch_import(&ctx, -1, "kernel32", "LoadLibraryA", &nargs, &cdecl);
  const auto resolve = [&](const char* symbol) {
    strcpy(reinterpret_cast<char*>(ctx.mem.base + name), symbol);
    x86_mem_write32(&ctx, stack + 4, module);
    x86_mem_write32(&ctx, stack + 8, name);
    return x86_dispatch_import(&ctx, -1, "kernel32", "GetProcAddress", &nargs, &cdecl);
  };
  const auto invoke = [&](u32 proc, u32 self, int words, u32 first = 0, u32 second = 0) {
    check(trt_pe32_is_trap(proc), "VC10 exception method resolves to a guest trap");
    if (!trt_pe32_is_trap(proc)) return u32{0};
    const int slot = static_cast<int>((proc - TRT_PE32_TRAP_BASE) / 4);
    char dll[64]{}, symbol[128]{};
    if (trt_pe32_trap_info(slot, dll, sizeof(dll), symbol, sizeof(symbol), nullptr, nullptr))
      return u32{0};
    ctx.regs.ecx = self;
    x86_mem_write32(&ctx, stack + 4, first);
    x86_mem_write32(&ctx, stack + 8, second);
    const u32 result = x86_dispatch_import(&ctx, slot, dll, symbol, &nargs, &cdecl);
    check(nargs == words && !cdecl, "VC10 thiscall pops explicit arguments and reads this from ECX");
    return result;
  };

  const u32 ctor = resolve("??0exception@std@@QAE@ABQBD@Z");
  const u32 copy = resolve("??0exception@std@@QAE@ABV01@@Z");
  const u32 empty = resolve("??0exception@std@@QAE@XZ");
  const u32 borrow = resolve("??0exception@std@@QAE@ABQBDH@Z");
  const u32 dtor = resolve("??1exception@std@@UAE@XZ");
  const u32 what = resolve("?what@exception@std@@UBEPBDXZ");
  const u32 assign = resolve("??4exception@std@@QAEAAV01@ABV01@@Z");
  check(module && !resolve("??_Eexception@std@@UAEPAXI@Z"),
        "VC10 internal deleting destructor is private to the synthetic vtable");
  check(invoke(ctor, source, 1, ref) == source, "VC10 message constructor returns this");
  check(invoke(copy, target, 1, source) == target, "VC10 exception copy constructor returns this");
  const u32 source_text = invoke(what, source, 0);
  const u32 target_text = invoke(what, target, 0);
  check(source_text && target_text && source_text != message && target_text != source_text &&
        x86_span_mapped(&ctx, target_text, sizeof("cross-page")) &&
        strcmp(reinterpret_cast<const char*>(ctx.mem.base + target_text), "cross-page") == 0,
        "VC10 constructor and copy independently own the complete cross-page message");
  invoke(dtor, source, 0);
  check(invoke(borrow, borrowed, 2, ref, 1) == borrowed && invoke(what, borrowed, 0) == message,
        "VC10 no-allocation constructor keeps the original guest pointer");
  check(invoke(assign, target, 1, target) == target && invoke(what, target, 0) == target_text,
        "VC10 self-assignment preserves the original owned message");
  check(invoke(assign, target, 1, borrowed) == target && invoke(what, target, 0) == message,
        "VC10 assignment replaces owned storage and preserves a borrowed message");
  invoke(dtor, borrowed, 0);
  check(x86_mem_read8(&ctx, message) == 'c', "VC10 destructor leaves borrowed memory alone");

  check(invoke(empty, source, 0) == source, "VC10 default constructor returns this");
  const u32 vtable = x86_mem_read32(&ctx, source);
  const u32 virtual_dtor = x86_mem_read32(&ctx, vtable);
  const u32 virtual_what = x86_mem_read32(&ctx, vtable + 4);
  const u32 fallback = invoke(virtual_what, source, 0);
  const u32 heap_object = x86_guest_alloc(&ctx, 12, 1);
  check(fallback && x86_span_mapped(&ctx, fallback, sizeof("Unknown exception")) &&
        strcmp(reinterpret_cast<const char*>(ctx.mem.base + fallback), "Unknown exception") == 0,
        "VC10 default what returns a guest-readable fallback through the virtual slot");
  check(heap_object && invoke(ctor, heap_object, 1, ref) == heap_object &&
        invoke(virtual_dtor, heap_object, 1, 1) == heap_object && !x86_guest_blocksize(&ctx, heap_object),
        "VC10 virtual deleting destructor releases the guest heap object");
  const u32 array = x86_guest_alloc(&ctx, 28, 1);
  if (array) x86_mem_write32(&ctx, array, 2);
  check(array && invoke(ctor, array + 4, 1, ref) == array + 4 &&
        invoke(ctor, array + 16, 1, ref) == array + 16 &&
        invoke(virtual_dtor, array + 4, 1, 3) == array + 4 && !x86_guest_blocksize(&ctx, array),
        "VC10 virtual array destructor consumes the PE32 array cookie and releases the allocation");
  x86_cpu_reset(&ctx);
}

// Wine's i386 CRT compiler helpers consume ST(0), or ST(1) and ST(0).
// Test the public name lookup before invoking its resulting guest trap.
static void test_versioned_ci_imports() {
  struct Sample { const char* symbol; double x, y, expected; bool binary; };
  const Sample samples[] = {
    {"_CIacos", 1, 0, 0, false}, {"_CIasin", 0, 0, 0, false},
    {"_CIatan", 1, 0, std::atan(1.), false}, {"_CIatan2", 1, -1, std::atan2(1., -1.), true},
    {"_CIcos", 0, 0, 1, false}, {"_CIcosh", 0, 0, 1, false},
    {"_CIexp", 1, 0, std::exp(1.), false}, {"_CIfmod", 17, 5, 2, true},
    {"_CIlog", 1, 0, 0, false}, {"_CIlog10", 100, 0, 2, false},
    {"_CIpow", 2, 3, 8, true}, {"_CIsin", .5, 0, std::sin(.5), false},
    {"_CIsinh", 1, 0, std::sinh(1.), false}, {"_CIsqrt", 49, 0, 7, false},
    {"_CItan", 1, 0, std::tan(1.), false}, {"_CItanh", 1, 0, std::tanh(1.), false}
  };
  x86_context ctx{};
  x86_cpu_init(&ctx);
  constexpr u32 name = 0x11000, symbol = 0x12000, stack = 0x14000;
  check(x86_mem_commit(&ctx, 0x10000, 0x10000) == 0, "x87 dynamic import fixture");
  ctx.regs.esp = stack;
  int nargs, cdecl;
  for (const char* dll : {"msvcr100.dll", "msvcr120.dll"}) {
    strcpy(reinterpret_cast<char*>(ctx.mem.base + name), dll);
    x86_mem_write32(&ctx, stack + 4, name);
    const u32 mod = x86_dispatch_import(&ctx, -1, "kernel32", "LoadLibraryA", &nargs, &cdecl);
    for (const auto& sample : samples) {
      strcpy(reinterpret_cast<char*>(ctx.mem.base + symbol), sample.symbol);
      x86_mem_write32(&ctx, stack + 4, mod);
      x86_mem_write32(&ctx, stack + 8, symbol);
      const u32 proc = x86_dispatch_import(&ctx, -1, "kernel32", "GetProcAddress", &nargs, &cdecl);
      check(mod && trt_pe32_is_trap(proc), sample.symbol);
      if (!trt_pe32_is_trap(proc)) continue;
      ctx.regs.fpu_top = 7;
      ctx.regs.fpu[7] = sample.binary ? sample.y : sample.x;
      ctx.regs.fpu[0] = sample.binary ? sample.x : 731.;
      ctx.regs.fpu[1] = 193.;
      ctx.regs.fpu_tags[0] = ctx.regs.fpu_tags[7] = 0;
      const int slot = static_cast<int>((proc - TRT_PE32_TRAP_BASE) / 4);
      x86_dispatch_import(&ctx, slot, dll, sample.symbol, &nargs, &cdecl);
      const unsigned top = sample.binary ? 0 : 7;
      check(ctx.regs.fpu_top == top && std::abs(ctx.regs.fpu[top] - sample.expected) < 1.e-12,
            "x87 import returns result in ST(0) and consumes exactly its inputs");
      check(ctx.regs.fpu_tags[top] == 0 && (sample.binary ? ctx.regs.fpu_tags[7] == 3 :
                ctx.regs.fpu[0] == 731.) && ctx.regs.fpu[1] == 193. &&
                ctx.regs.esp == stack && nargs == 0 && cdecl, "x87 import preserves adjacent stack and ABI");
    }
  }
  x86_cpu_reset(&ctx);
}

static void test_versioned_crt_bit_ops() {
  using Swap16 = u16(TRT_GUEST_ABI*)(u16);
  using Swap32 = u32(TRT_GUEST_ABI*)(u32);
  using Swap64 = u64(TRT_GUEST_ABI*)(u64);
  using Rotate32 = u32(TRT_GUEST_ABI*)(u32, i32);
  using Rotate64 = u64(TRT_GUEST_ABI*)(u64, i32);
  constexpr u64 input = 0x0123456789abcdefull;
  x86_context ctx{};
  x86_cpu_init(&ctx);
  const bool allocated = x86_mem_commit(&ctx, 0x10000, 0x10000) == 0;
  check(allocated, "versioned CRT bit operations guest memory");
  if (!allocated) return;
  ctx.regs.esp = 0x1F000;
  for (const char* module : {"msvcr100.dll", "msvcr120.dll"}) {
    auto swap16 = resolve_fn<Swap16>(module, "_byteswap_ushort");
    auto swap32 = resolve_fn<Swap32>(module, "_byteswap_ulong");
    auto swap64 = resolve_fn<Swap64>(module, "_byteswap_uint64");
    auto rotate_left = resolve_fn<Rotate32>(module, "_rotl");
    auto rotate_right = resolve_fn<Rotate32>(module, "_rotr");
    auto rotate_long_left = resolve_fn<Rotate32>(module, "_lrotl");
    auto rotate_long_right = resolve_fn<Rotate32>(module, "_lrotr");
    auto rotate64_left = resolve_fn<Rotate64>(module, "_rotl64");
    auto rotate64_right = resolve_fn<Rotate64>(module, "_rotr64");
    check(swap16 && swap16(0x1234) == 0x3412, "PE64 16-bit CRT byte swap");
    check(swap32 && swap32(0x12345678) == 0x78563412, "PE64 32-bit CRT byte swap");
    check(swap64 && swap64(input) == 0xefcdab8967452301ull, "PE64 64-bit CRT byte swap");
    check(rotate_left && rotate_left(0x80000000, 33) == 1 &&
              rotate_left(1, 32) == 1, "PE64 CRT rotation masks shift");
    check(rotate_right && rotate_right(1, 1) == 0x80000000,
          "PE64 CRT right rotation");
    check(rotate_long_left && rotate_long_right && rotate_long_left(1, -1) == 0x80000000 &&
              rotate_long_right(1, -1) == 2, "Windows unsigned long rotates at 32 bits");
    check(rotate64_left && rotate64_left(input, 64) == input &&
              rotate64_left(input, 8) == 0x23456789abcdef01ull, "PE64 64-bit left rotation");
    check(rotate64_right && rotate64_right(1, 1) == (1ull << 63), "PE64 64-bit right rotation");
    const auto call = [&](const char* symbol, std::initializer_list<u32> values, bool wide) {
      u32 pos = ctx.regs.esp + 4;
      for (u32 value : values) {
        x86_mem_write32(&ctx, pos, value);
        pos += 4;
      }
      int nargs = 0, caller_cleans = 0;
      const u32 low = x86_dispatch_import(&ctx, -1, module, symbol, &nargs, &caller_cleans);
      check(nargs == static_cast<int>(values.size()) && caller_cleans,
            "CRT bit operation uses x86 cdecl stack layout");
      return wide ? (u64(ctx.regs.edx) << 32) | low : u64(low);
    };
    check(call("_byteswap_ushort", {0xabcd1234}, false) == 0x3412, "PE32 16-bit CRT byte swap");
    check(call("_byteswap_ulong", {0x12345678}, false) == 0x78563412, "PE32 32-bit CRT byte swap");
    check(call("_byteswap_uint64", {u32(input), u32(input >> 32)}, true) ==
              0xefcdab8967452301ull, "PE32 64-bit CRT byte swap");
    check(call("_rotl", {1, ~u32(0)}, false) == 0x80000000, "PE32 CRT left rotation");
    check(call("_rotr", {1, 33}, false) == 0x80000000, "PE32 CRT right rotation");
    check(call("_lrotl", {0x80000000, 1}, false) == 1, "PE32 CRT long left rotation");
    check(call("_lrotr", {1, 1}, false) == 0x80000000, "PE32 CRT long right rotation");
    check(call("_rotl64", {u32(input), u32(input >> 32), 8}, true) ==
              0x23456789abcdef01ull, "PE32 64-bit left rotation");
    check(call("_rotr64", {1, 0, 1}, true) == (1ull << 63), "PE32 64-bit right rotation");
  }
  x86_cpu_reset(&ctx);
}

static void test_vc14_numeric_traits() {
  using Dtest = i16(TRT_GUEST_ABI*)(const double*);
  using Ftest = i16(TRT_GUEST_ABI*)(const float*);
  using Dmath = double(TRT_GUEST_ABI*)(double, double);
  using Fmath = float(TRT_GUEST_ABI*)(float, float);
  constexpr char module[] = "msvcp140.dll";
  const double categories[] = {
      0., 5., std::numeric_limits<double>::denorm_min(),
      std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()};
  constexpr i16 codes[] = {0, -1, -2, 1, 2};
  for (const char* name : {"_Dtest", "_LDtest"}) {
    auto test = resolve_fn<Dtest>(module, name);
    for (size_t i = 0; i < sizeof(codes) / sizeof(codes[0]); ++i)
      check(test && test(&categories[i]) == codes[i], "VC14 double classification uses Windows codes");
  }
  auto test_float = resolve_fn<Ftest>(module, "_FDtest");
  const float denormal = std::numeric_limits<float>::denorm_min();
  check(test_float && test_float(&denormal) == -2, "VC14 float subnormal is not promoted");
  for (const char* name : {"_Cosh", "_LCosh", "_Sinh", "_LSinh"}) {
    const double expected = strstr(name, "Cosh") ? 3 * std::cosh(0.5) : 3 * std::sinh(0.5);
    auto math = resolve_fn<Dmath>(module, name);
    check(math && std::abs(math(0.5, 3.) - expected) < 1e-12, name);
  }
  for (const char* name : {"_FCosh", "_FSinh"}) {
    const double expected = strstr(name, "Cosh") ? 3 * std::cosh(0.5) : 3 * std::sinh(0.5);
    auto math = resolve_fn<Fmath>(module, name);
    check(math && std::abs(math(.5f, 3.f) - expected) < 1e-6, name);
  }
  x86_context ctx{};
  x86_cpu_init(&ctx);
  const bool allocated = x86_mem_commit(&ctx, 0x10000, 0x10000) == 0;
  check(allocated, "VC14 numeric traits guest memory");
  if (!allocated) return;
  ctx.regs.esp = 0x1F000;
  const u32 value = 0x11000;
  const auto call = [&](const char* name, const void* args, size_t bytes) {
    memcpy(ctx.mem.base + ctx.regs.esp + 4, args, bytes);
    int nargs = 0, cdecl = 0;
    const u32 result = x86_dispatch_import(&ctx, -1, module, name, &nargs, &cdecl);
    check(nargs == int(bytes / sizeof(u32)) && cdecl, "VC14 cdecl numeric arity");
    return result;
  };
  memcpy(ctx.mem.base + value, &denormal, sizeof(denormal));
  check(i16(call("_FDtest", &value, sizeof(value))) == -2, "PE32 VC14 classifies float subnormal");
  memcpy(ctx.mem.base + value, &categories[3], sizeof(double));
  for (const char* name : {"_Dtest", "_LDtest"})
    check(i16(call(name, &value, sizeof(value))) == 1, "PE32 VC14 classifies double infinity");
  const double doubles[] = {.5, 3.};
  for (const char* name : {"_Cosh", "_LCosh", "_Sinh", "_LSinh"}) {
    const u32 top = ctx.regs.fpu_top;
    call(name, doubles, sizeof(doubles));
    const double expected = strstr(name, "Cosh") ? 3 * std::cosh(0.5) : 3 * std::sinh(0.5);
    check(ctx.regs.fpu_top == ((top + 7) & 7) &&
              std::abs(ctx.regs.fpu[ctx.regs.fpu_top] - expected) < 1e-12,
          "PE32 VC14 double math returns ST(0)");
  }
  const float floats[] = {.5f, 3.f};
  for (const char* name : {"_FCosh", "_FSinh"}) {
    const u32 top = ctx.regs.fpu_top;
    call(name, floats, sizeof(floats));
    const double expected = strstr(name, "Cosh") ? 3 * std::cosh(0.5) : 3 * std::sinh(0.5);
    check(ctx.regs.fpu_top == ((top + 7) & 7) &&
              std::abs(ctx.regs.fpu[ctx.regs.fpu_top] - expected) < 1e-6,
          "PE32 VC14 float math returns ST(0)");
  }
  x86_cpu_reset(&ctx);
}

static void test_wineport_crt() {
  // ---- PE64: the new symbols resolve in the bridge tables ----
  static const char* const k_msvcrt_syms[] = {
      "abs", "labs", "_ftol", "_filelength", "_setmode", "_localtime64",
      "__sys_nerr", "_encoded_null", "__p__fmode", "__p__commode",
      "__p___initenv", "__p__environ", "__p___argv", "__p__acmdln",
      "__p___argc", "__p__timezone", "__p__tzname", "__dllonexit", "_open",
      "fgetc", "_adjust_fdiv", "_environ", "__CppXcptFilter",
      "__C_specific_handler", "??1type_info@@UAE@XZ",
      "?_type_info_dtor_internal_method@type_info@@QEAAXXZ",
  };
  for (const char* sym : k_msvcrt_syms)
    check(resolve_fn<void*>("msvcrt.dll", sym) != nullptr, sym);
  static const char* const k_vc10_syms[] = {
      "__iob_func", "_amsg_exit", "_chmod", "_fdopen", "_fileno", "_fstat64",
      "_get_osfhandle", "_gmtime64", "_lseeki64", "_read", "_strdup",
      "_stricmp", "_strnicmp", "_strtoi64", "_time64", "_timezone", "fflush",
      "fgets", "fprintf", "fputc", "fputs", "isalpha", "isdigit", "isgraph",
      "islower", "isprint", "isspace", "isupper", "isxdigit", "sscanf",
      "strerror", "strncat", "strncmp", "strrchr", "strtol", "tolower",
      "__C_specific_handler", "__CppXcptFilter", "__dllonexit", "__sys_nerr",
      "_encoded_null", "_environ", "_open", "_setmode", "fgetc",
      "?_type_info_dtor_internal_method@type_info@@QEAAXXZ",
  };
  for (const char* sym : k_vc10_syms)
    check(resolve_fn<void*>("msvcr100.dll", sym) != nullptr, sym);
  static const char* const k_vc80_syms[] = {
      "__iob_func", "_fileno", "_mkdir", "_snprintf", "_strtoui64", "_time64",
      "_vsnprintf", "atoi", "clock", "feof", "fflush", "fprintf", "localeconv",
      "memchr", "rand", "srand", "strcspn", "vfprintf", "vsprintf",
      "_filelength", "_localtime64", "abs", "labs",
  };
  for (const char* sym : k_vc80_syms)
    check(resolve_fn<void*>("msvcr80.dll", sym) != nullptr, sym);
  static const char* const k_vc12_syms[] = {
      "_amsg_exit", "_errno", "atof", "floor", "ldexp", "memchr", "rand",
      "srand", "toupper", "??1type_info@@UAE@XZ",
      "?_type_info_dtor_internal_method@type_info@@QEAAXXZ",
      "__CppXcptFilter", "__dllonexit", "_initterm", "_initterm_e",
      "??2@YAPEAX_K@Z",
  };
  for (const char* sym : k_vc12_syms)
    check(resolve_fn<void*>("msvcr120.dll", sym) != nullptr, sym);
  check(resolve_fn<void*>("ntdll.dll", "VerSetConditionMask") != nullptr,
        "ntdll VerSetConditionMask");
  // run384: CreateIcon (egui-test sole missing import) + LoadAccelerators
  // (severedchains sole missing_api) must resolve with exact ABI arity.
  {
    using CreateIconFn = void* (TRT_GUEST_ABI*)(void*, int, int, u8, u8,
                                                 const u8*, const u8*);
    auto create_icon = resolve_fn<CreateIconFn>("user32.dll", "CreateIcon");
    auto get_icon_info = resolve_fn<int(TRT_GUEST_ABI*)(void*, void*)>(
        "user32.dll", "GetIconInfo");
    auto destroy_icon = resolve_fn<int(TRT_GUEST_ABI*)(void*)>(
        "user32.dll", "DestroyIcon");
    static const u8 k_bits[64] = {};
    void* icon = create_icon ? create_icon(nullptr, 16, 24, 1, 32,
                                           k_bits, k_bits) : nullptr;
    struct { i32 f_icon; u32 x_hot; u32 y_hot; u32 pad;
             void* mask; void* color; } info{};
    check(icon && get_icon_info && get_icon_info(icon, &info) &&
          info.x_hot == 8 && info.y_hot == 12,
          "run384 CreateIcon allocates pool icon with requested size");
    check(icon && destroy_icon && destroy_icon(icon) == 1,
          "run384 DestroyIcon frees CreateIcon handle");
    check(create_icon && !create_icon(nullptr, -1, 16, 1, 32,
                                     k_bits, k_bits),
          "run384 CreateIcon rejects negative width");
    check(trt_abi_arg_count("user32", "CreateIcon") == 7 &&
          trt_abi_arg_count("user32", "LoadAcceleratorsA") == 2 &&
          trt_abi_arg_count("user32", "LoadAcceleratorsW") == 2,
          "run384 CreateIcon/LoadAccelerators ABI arity");
    using LoadAccelFn = void* (TRT_GUEST_ABI*)(void*, const void*);
    auto load_accel_a = resolve_fn<LoadAccelFn>("user32.dll",
                                                "LoadAcceleratorsA");
    auto load_accel_w = resolve_fn<LoadAccelFn>("user32.dll",
                                                "LoadAcceleratorsW");
    check(load_accel_a && load_accel_w &&
          !load_accel_a(nullptr, (const void*)(uintptr_t)4242) &&
          !load_accel_w(nullptr, nullptr),
          "run384 LoadAccelerators missing resource returns nullptr");
  }

  // run385: TLOU (62 bad) + Wallpaper Engine (23 bad) named missing surface.
  {
    auto local_alloc = resolve_fn<void*(TRT_GUEST_ABI*)(u32, u64)>(
        "kernel32.dll", "LocalAlloc");
    auto local_lock = resolve_fn<void*(TRT_GUEST_ABI*)(void*)>(
        "kernel32.dll", "LocalLock");
    auto local_unlock = resolve_fn<int(TRT_GUEST_ABI*)(void*)>(
        "kernel32.dll", "LocalUnlock");
    auto local_flags = resolve_fn<u32(TRT_GUEST_ABI*)(void*)>(
        "kernel32.dll", "LocalFlags");
    auto local_free = resolve_fn<void*(TRT_GUEST_ABI*)(void*)>(
        "kernel32.dll", "LocalFree");
    void* mem = local_alloc ? local_alloc(0x40, 64) : nullptr;
    check(mem && local_lock && local_lock(mem) == mem &&
          local_flags && local_flags(mem) == 0 &&
          local_unlock && local_unlock(mem) == 0,
          "run385 LocalLock/Flags/Unlock fixed-memory semantics");
    check(local_flags && local_flags(nullptr) == 0x8000u,
          "run385 LocalFlags NULL is LMEM_INVALID_HANDLE");
    if (mem && local_free) local_free(mem);
    auto get_profile_w = resolve_fn<u32(TRT_GUEST_ABI*)(const u16*,
        const u16*, int)>("kernel32.dll", "GetProfileIntW");
    static const u16 k_app[] = {'r','u','n','3','8','5',0};
    static const u16 k_key[] = {'n','o','p','e',0};
    check(get_profile_w && get_profile_w(k_app, k_key, 4242) == 4242,
          "run385 GetProfileIntW missing key returns default");
    auto get_ui_lang = resolve_fn<u16(TRT_GUEST_ABI*)()>(
        "kernel32.dll", "GetThreadUILanguage");
    check(get_ui_lang && get_ui_lang() == 0x0409,
          "run385 GetThreadUILanguage en-US");
    auto discard = resolve_fn<int(TRT_GUEST_ABI*)(void*, u64, u32)>(
        "kernel32.dll", "DiscardVirtualMemory");
    static u8 page[4096];
    check(discard && discard(page, sizeof(page), 0) == 1 &&
          discard(page, sizeof(page), 1) == 0 && discard(nullptr, 1, 0) == 0,
          "run385 DiscardVirtualMemory validation");
    auto is_text_unicode = resolve_fn<int(TRT_GUEST_ABI*)(const void*, int,
        int*)>("advapi32.dll", "IsTextUnicode");
    static const u16 k_wide[] = {'H','e','l','l','o',0};
    int itu = 0xFFFF;
    check(is_text_unicode &&
          is_text_unicode(k_wide, (int)sizeof(k_wide), &itu) == 1 &&
          (itu & 0x0004),
          "run385 IsTextUnicode detects ASCII16");
    static const char k_ansi[] = "Hello world, plain ansi text here";
    itu = 0xFFFF;
    check(is_text_unicode &&
          is_text_unicode(k_ansi, (int)sizeof(k_ansi), &itu) == 0,
          "run385 IsTextUnicode rejects plain ANSI");
    auto cm_size = resolve_fn<int(TRT_GUEST_ABI*)(u32*, const u16*, u32)>(
        "cfgmgr32.dll", "CM_Get_Device_ID_List_SizeW");
    auto cm_list = resolve_fn<int(TRT_GUEST_ABI*)(const u16*, u16*, u32, u32)>(
        "cfgmgr32.dll", "CM_Get_Device_ID_ListW");
    u32 cm_len = 0;
    static u16 cm_buf[4096];
    check(cm_size && cm_list && cm_size(&cm_len, nullptr, 0) == 0 &&
          cm_len > 1 && cm_len <= 4096 &&
          cm_list(nullptr, cm_buf, cm_len, 0) == 0 && cm_buf[0] == 'H',
          "run385 CM_Get_Device_ID_ListW lists present devices");
    u32 cm_small = 0;
    check(cm_size && cm_size(&cm_small, nullptr, 0x8000) == 0x04,
          "run385 CM_Get_Device_ID_List_SizeW bad flag CR_INVALID_FLAG");
    // run401: FieldOrders035 cfgmgr32 notification/interface-property trio.
    auto cm_iface_prop = resolve_fn<int(TRT_GUEST_ABI*)(
        const u16*, const void*, u32*, u8*, u32*, u32)>(
        "cfgmgr32.dll", "CM_Get_Device_Interface_PropertyW");
    auto cm_iface_list = resolve_fn<int(TRT_GUEST_ABI*)(
        const void*, const u16*, u16*, u32, u32)>(
        "cfgmgr32.dll", "CM_Get_Device_Interface_ListW");
    struct { u32 d1; u16 d2, d3; u8 d4[8]; } hid_guid401 = {
        0x4d1e55b2, 0xf16f, 0x11cf,
        {0x88, 0xcb, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30}};
    static u16 iface401[512];
    struct { u32 d1; u16 d2, d3; u8 d4[8]; u32 pid; } desc_key401 = {
        0xa45c254e, 0xdf1c, 0x4efd,
        {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}, 2};
    u32 ptype401 = 0, plen401 = 0;
    check(cm_iface_list && cm_iface_prop &&
          cm_iface_list(&hid_guid401, nullptr, iface401, 512, 0) == 0 &&
          iface401[0] != 0 &&
          cm_iface_prop(iface401, &desc_key401, &ptype401, nullptr,
                        &plen401, 0) == 0x1A && plen401 > 2,
          "run401 CM_Get_Device_Interface_PropertyW sizes DeviceDesc");
    static const u16 k_bogus_iface[] = {'n','o','p','e',0};
    plen401 = 64;
    check(cm_iface_prop &&
          cm_iface_prop(k_bogus_iface, &desc_key401, &ptype401, nullptr,
                        &plen401, 0) == 0x37 && plen401 == 0,
          "run401 unknown interface CR_NO_SUCH_DEVICE_INTERFACE");
    auto cm_reg = resolve_fn<int(TRT_GUEST_ABI*)(
        const void*, void*, void*, void**)>(
        "cfgmgr32.dll", "CM_Register_Notification");
    auto cm_unreg = resolve_fn<int(TRT_GUEST_ABI*)(void*)>(
        "cfgmgr32.dll", "CM_Unregister_Notification");
    u32 filter401[16] = {64, 0, 0};  // cbSize, Flags, DEVICEINTERFACE
    void* notify401 = nullptr;
    check(cm_reg && cm_unreg &&
          cm_reg(filter401, nullptr, (void*)(uintptr_t)1, &notify401) == 0 &&
          notify401 != nullptr && cm_unreg(notify401) == 0 &&
          cm_unreg(notify401) == 0x03 && cm_unreg(nullptr) == 0x03,
          "run401 CM notification register/unregister lifecycle");
    u32 bad_filter401[16] = {4, 0, 0};
    check(cm_reg && cm_reg(bad_filter401, nullptr,
                           (void*)(uintptr_t)1, &notify401) == 0x3B,
          "run401 CM_Register_Notification bad cbSize CR_INVALID_STRUCTURE_SIZE");
    check(trt_abi_arg_count("cfgmgr32",
                            "CM_Get_Device_Interface_PropertyW") == 6 &&
          trt_abi_arg_count("cfgmgr32", "CM_Register_Notification") == 4 &&
          trt_abi_arg_count("cfgmgr32", "CM_Unregister_Notification") == 1,
          "run401 ABI arity for cfgmgr32 trio");
    auto setup_loc = resolve_fn<int(TRT_GUEST_ABI*)(const u16*, void*,
        const u16*, u16*, u32, u32*)>(
        "setupapi.dll", "SetupGetInfDriverStoreLocationW");
    u32 req = 99;
    check(setup_loc && setup_loc(k_app, nullptr, nullptr, cm_buf, 64,
                                 &req) == 0 && req == 0,
          "run385 SetupGetInfDriverStoreLocationW no driver store");
    auto crypt_verify = resolve_fn<int(TRT_GUEST_ABI*)(const void*, u32,
        const u8*, u32, u8*, u32*, void**)>(
        "crypt32.dll", "CryptVerifyMessageSignature");
    u32 pcb = 7; void* cert = (void*)(uintptr_t)1;
    check(crypt_verify && crypt_verify(nullptr, 0, (const u8*)"x", 1,
                                       nullptr, &pcb, &cert) == 0 &&
          pcb == 0 && cert == nullptr,
          "run385 CryptVerifyMessageSignature honest NO_SIGNER failure");
    auto dup_icon = resolve_fn<void*(TRT_GUEST_ABI*)(void*, void*)>(
        "user32.dll", "DuplicateIcon");
    auto create_icon2 = resolve_fn<void*(TRT_GUEST_ABI*)(void*, int, int,
        u8, u8, const u8*, const u8*)>("user32.dll", "CreateIcon");
    auto destroy_icon2 = resolve_fn<int(TRT_GUEST_ABI*)(void*)>(
        "user32.dll", "DestroyIcon");
    static const u8 k_bits2[64] = {};
    void* icon = create_icon2 ? create_icon2(nullptr, 16, 16, 1, 32,
                                             k_bits2, k_bits2) : nullptr;
    void* copy = (icon && dup_icon) ? dup_icon(nullptr, icon) : nullptr;
    check(icon && copy && copy != icon,
          "run385 DuplicateIcon allocates a distinct pool icon");
    check(dup_icon && !dup_icon(nullptr, nullptr),
          "run385 DuplicateIcon NULL rejected");
    if (copy && destroy_icon2) destroy_icon2(copy);
    if (icon && destroy_icon2) destroy_icon2(icon);
    auto create_dc = resolve_fn<void*(TRT_GUEST_ABI*)(void*)>(
        "gdi32.dll", "CreateCompatibleDC");
    void* dc = create_dc ? create_dc(nullptr) : nullptr;
    if (dc) {
      auto set_mapper = resolve_fn<u32(TRT_GUEST_ABI*)(void*, u32)>(
          "gdi32.dll", "SetMapperFlags");
      check(set_mapper && set_mapper(dc, 1) == 0 && set_mapper(dc, 0) == 1,
            "run385 SetMapperFlags stores and returns previous");
      auto set_just = resolve_fn<int(TRT_GUEST_ABI*)(void*, int, int)>(
          "gdi32.dll", "SetTextJustification");
      check(set_just && set_just(dc, 10, 2) == 1,
            "run385 SetTextJustification accepts");
      auto set_adj = resolve_fn<int(TRT_GUEST_ABI*)(void*, const void*)>(
          "gdi32.dll", "SetColorAdjustment");
      auto get_adj = resolve_fn<int(TRT_GUEST_ABI*)(void*, void*)>(
          "gdi32.dll", "GetColorAdjustment");
      u8 adj[24] = {}; adj[0] = 24; adj[4] = 0x10; adj[5] = 0x27;
      u8 adj_out[24] = {};
      check(set_adj && get_adj && set_adj(dc, adj) == 1 &&
            get_adj(dc, adj_out) == 1 && adj_out[0] == 24 &&
            adj_out[4] == 0x10,
            "run385 Set/GetColorAdjustment round-trip");
      auto draw_frame = resolve_fn<int(TRT_GUEST_ABI*)(void*, i32*, u32,
          u32)>("user32.dll", "DrawFrameControl");
      i32 rc[4] = {0, 0, 40, 20};
      check(draw_frame && draw_frame(dc, rc, 4, 0) == 1 &&
            draw_frame(dc, rc, 99, 0) == 0,
            "run385 DrawFrameControl draws, bad type rejected");
      auto draw_state = resolve_fn<int(TRT_GUEST_ABI*)(void*, void*, void*,
          u64, u64, int, int, int, int, u32)>("user32.dll", "DrawStateW");
      check(draw_state && draw_state(dc, nullptr, nullptr,
                                     (u64)(uintptr_t)k_wide, 0, 0, 24,
                                     80, 16, 1) == 1,
            "run385 DrawStateW DST_TEXT draws");
      auto gray = resolve_fn<int(TRT_GUEST_ABI*)(void*, void*, void*, u64,
          int, int, int, int, int)>("user32.dll", "GrayStringA");
      check(gray && gray(dc, nullptr, nullptr, (u64)(uintptr_t)"Gray", -1,
                         0, 44, 80, 16) == 1,
            "run385 GrayStringA draws gray text");
    }
    check(trt_abi_arg_count("kernel32", "LocalLock") == 1 &&
          trt_abi_arg_count("kernel32", "GetProfileIntW") == 3 &&
          trt_abi_arg_count("kernel32", "DiscardVirtualMemory") == 3 &&
          trt_abi_arg_count("advapi32", "IsTextUnicode") == 3 &&
          trt_abi_arg_count("gdi32", "SetMapperFlags") == 2 &&
          trt_abi_arg_count("user32", "DrawFrameControl") == 4 &&
          trt_abi_arg_count("user32", "DrawStateW") == 10 &&
          trt_abi_arg_count("user32", "GrayStringA") == 9 &&
          trt_abi_arg_count("user32", "DuplicateIcon") == 2 &&
          trt_abi_arg_count("crypt32", "CryptVerifyMessageSignature") == 7 &&
          trt_abi_arg_count("cfgmgr32", "CM_Get_Device_ID_ListW") == 4 &&
          trt_abi_arg_count("setupapi",
                            "SetupGetInfDriverStoreLocationW") == 6,
          "run385 ABI arity for new surface");
  }

  // ---- PE32: trap-lane dispatch on a guest context ----
  x86_context ctx{};
  x86_cpu_init(&ctx);
  check(x86_mem_commit(&ctx, 0x00010000u, 0x40000u) == 0, "wineport commit guest");
  ctx.regs.esp = 0x0003F000u;
  ctx.regs.eip = 0xF0000010u;
  ctx.regs.fs_base = 0x00030000u;
  x86_mem_write32(&ctx, ctx.regs.fs_base, 0xFFFFFFFFu);

  // Scratch string area in guest memory (bump allocator).
  uint32_t scratch = 0x00020000u;
  auto guest_str = [&](const char* s) -> uint32_t {
    uint32_t va = scratch;
    size_t l = strlen(s) + 1;
    memcpy(ctx.mem.base + va, s, l);
    scratch += (uint32_t)((l + 15) & ~15u);
    return va;
  };
  auto call = [&](const char* mod, const char* sym, const uint32_t* a, int n) -> uint32_t {
    int on = 0, oc = 0;
    ctx.regs.esp = 0x0003F000u;
    x86_mem_write32(&ctx, ctx.regs.esp, 0x00401000u);
    for (int i = 0; i < n; i++)
      x86_mem_write32(&ctx, ctx.regs.esp + 4 + (uint32_t)i * 4, a[i]);
    return x86_dispatch_import(&ctx, -1, mod, sym, &on, &oc);
  };
  auto call1 = [&](const char* mod, const char* sym, uint32_t a0) -> uint32_t {
    uint32_t a[1] = {a0};
    return call(mod, sym, a, 1);
  };
  auto call2 = [&](const char* mod, const char* sym, uint32_t a0, uint32_t a1) -> uint32_t {
    uint32_t a[2] = {a0, a1};
    return call(mod, sym, a, 2);
  };

  // Scalars / ctype / math (msvcr100 + msvcr120 + msvcr80).
  check(call1("msvcr100.dll", "abs", (uint32_t)-7) == 7u, "wineport msvcr100 abs");
  check(call1("msvcr80.dll", "labs", (uint32_t)-123) == 123u, "wineport msvcr80 labs");
  check(call1("msvcr120.dll", "toupper", (uint32_t)'a') == (uint32_t)'A',
        "wineport msvcr120 toupper");
  check(call1("msvcr100.dll", "isdigit", (uint32_t)'5') == 1u, "wineport isdigit");
  check(call1("msvcr100.dll", "isalpha", (uint32_t)'5') == 0u, "wineport isalpha false");
  // rand() is deterministic per seed on a given host libc.
  check(call1("msvcr120.dll", "srand", 42u) == 0u, "wineport srand");
  uint32_t r1 = call1("msvcr120.dll", "rand", 0u);
  check(call1("msvcr120.dll", "srand", 42u) == 0u, "wineport srand again");
  check(call1("msvcr120.dll", "rand", 0u) == r1, "wineport rand deterministic");
  // Windows x86 cdecl returns floating-point results at ST(0).
  {
    const u32 top = ctx.regs.fpu_top;
    call1("msvcr120.dll", "atof", guest_str("3.5"));
    const u32 result = ctx.regs.fpu_top;
    check(result == ((top + 7) & 7) && ctx.regs.fpu[result] == 3.5 &&
              ctx.regs.fpu_tags[result] == 0, "wineport msvcr120 atof returns x87 double");
  }
  {
    const u32 top = ctx.regs.fpu_top;
    double in = 3.7;
    u64 bits = 0;
    memcpy(&bits, &in, sizeof(bits));
    u32 args[] = {u32(bits), u32(bits >> 32)};
    call("msvcr100.dll", "floor", args, 2);
    const u32 result = ctx.regs.fpu_top;
    check(result == ((top + 7) & 7) && ctx.regs.fpu[result] == 3.0 &&
              ctx.regs.fpu_tags[result] == 0, "wineport msvcr100 floor returns x87 double");
  }
  // atoi / _strtoi64 / _strtoui64.
  check(call1("msvcr80.dll", "atoi", guest_str("42")) == 42u, "wineport msvcr80 atoi");
  {
    uint32_t s = guest_str("-1234567890123");
    uint32_t end_va = scratch;
    scratch += 16;
    uint32_t a[3] = {s, end_va, 10};
    uint32_t lo = call("msvcr100.dll", "_strtoi64", a, 3);
    int64_t v = (int64_t)((uint64_t)lo | ((uint64_t)ctx.regs.edx << 32));
    check(v == -1234567890123LL, "wineport msvcr100 _strtoi64");
  }
  // Strings.
  check(call2("msvcr100.dll", "_stricmp", guest_str("Hello"), guest_str("hELLO")) == 0u,
        "wineport _stricmp");
  {
    uint32_t a = guest_str("Hello");
    uint32_t b = guest_str("hELLO");
    check(call("msvcr100.dll", "_strnicmp", (uint32_t[]){a, b, 5}, 3) == 0u,
          "wineport _strnicmp");
  }
  {
    uint32_t a = guest_str("hello");
    uint32_t b = guest_str("hello");
    uint32_t r = call("msvcr100.dll", "strncmp", (uint32_t[]){a, b, 5}, 3);
    check(r == 0u, "wineport strncmp identical strings");
  }
  {
    // strrchr("hello", 'l') -> offset 3.
    uint32_t s = guest_str("hello");
    uint32_t r = call2("msvcr100.dll", "strrchr", s, (uint32_t)'l');
    check(r == s + 3, "wineport strrchr");
  }
  {
    // _strdup("dup") -> new guest string, same content.
    uint32_t s = guest_str("dup");
    uint32_t r = call1("msvcr100.dll", "_strdup", s);
    check(r != 0 && r != s && strcmp((const char*)(ctx.mem.base + r), "dup") == 0,
          "wineport _strdup");
  }
  {
    // memchr("abcde", 'c', 5) -> offset 2.
    uint32_t s = guest_str("abcde");
    uint32_t r = call("msvcr80.dll", "memchr", (uint32_t[]){s, (uint32_t)'c', 5}, 3);
    check(r == s + 2, "wineport msvcr80 memchr");
  }
  {
    // strcspn("abc123", "123") -> 3.
    uint32_t a = guest_str("abc123");
    uint32_t b = guest_str("123");
    check(call2("msvcr80.dll", "strcspn", a, b) == 3u, "wineport strcspn");
  }
  {
    // strerror(2) -> non-empty guest string.
    uint32_t r = call1("msvcr100.dll", "strerror", 2);
    check(r != 0 && ctx.mem.base[r] != 0, "wineport strerror");
  }

  // Time.
  {
    uint32_t t_va = scratch;
    scratch += 16;
    uint32_t lo = call1("msvcr100.dll", "_time64", t_va);
    int64_t t = (int64_t)((uint64_t)lo | ((uint64_t)ctx.regs.edx << 32));
    check(t > 1700000000LL, "wineport _time64 returns a sane epoch");
    int64_t stored = (int64_t)((uint64_t)x86_mem_read32(&ctx, t_va) |
                                ((uint64_t)x86_mem_read32(&ctx, t_va + 4) << 32));
    check(stored == t, "wineport _time64 writes through the out-param");
  }
  {
    // _gmtime64(0) -> 1970-01-01 00:00:00, Thursday (wday 4), yday 0.
    uint32_t secs_va = scratch;
    scratch += 16;
    uint32_t tm_va = scratch;
    scratch += 64;
    x86_mem_write32(&ctx, secs_va, 0);
    x86_mem_write32(&ctx, secs_va + 4, 0);
    uint32_t r = call2("msvcr100.dll", "_gmtime64", secs_va, tm_va);
    check(r == tm_va && x86_mem_read32(&ctx, tm_va + 4 * 3) == 1u &&
              x86_mem_read32(&ctx, tm_va + 4 * 4) == 0u &&
              x86_mem_read32(&ctx, tm_va + 4 * 5) == 70u &&
              x86_mem_read32(&ctx, tm_va + 4 * 6) == 4u,
          "wineport _gmtime64 epoch");
  }
  {
    // _localtime64(0) -> same as UTC here (bridge has no DST data).
    uint32_t secs_va = scratch;
    scratch += 16;
    uint32_t tm_va = scratch;
    scratch += 64;
    x86_mem_write32(&ctx, secs_va, 0);
    x86_mem_write32(&ctx, secs_va + 4, 0);
    uint32_t r = call2("msvcr80.dll", "_localtime64", secs_va, tm_va);
    check(r == tm_va && x86_mem_read32(&ctx, tm_va + 4 * 5) == 70u,
          "wineport _localtime64 epoch");
  }

  // Data exports / __p__* (msvcr100 trap lane).
  {
    uint32_t tz = call1("msvcr100.dll", "__p__timezone", 0u);
    check(tz != 0, "wineport __p__timezone returns a cell");
    uint32_t tzn = call1("msvcr100.dll", "__p__tzname", 0u);
    check(tzn != 0 && x86_mem_read32(&ctx, tzn) != 0, "wineport __p__tzname");
    uint32_t en = call1("msvcr120.dll", "_errno", 0u);
    check(en != 0, "wineport _errno returns a cell");
    uint32_t sn = call1("msvcr100.dll", "__sys_nerr", 0u);
    check(sn != 0 && x86_mem_read32(&ctx, sn) == 43u, "wineport __sys_nerr is 43");
    uint32_t ev = call1("msvcr100.dll", "_environ", 0u);
    check(ev != 0, "wineport _environ returns the env block");
    check(call1("msvcr100.dll", "_encoded_null", 0u) == 0u, "wineport _encoded_null is NULL");
    uint32_t iob = call1("msvcr100.dll", "__iob_func", 0u);
    check(iob != 0 && x86_mem_read32(&ctx, iob + 16) == 0u &&
              x86_mem_read32(&ctx, iob + 32 + 16) == 1u &&
              x86_mem_read32(&ctx, iob + 64 + 16) == 2u,
          "wineport __iob_func stdin/stdout/stderr _file 0/1/2");
  }
  // EH.
  check(call1("msvcr100.dll", "__CppXcptFilter", 0xE06D7363u) == 1u,
        "wineport __CppXcptFilter C++ exception");
  check(call1("msvcr100.dll", "__CppXcptFilter", 0xC0000005u) == 0u,
        "wineport __CppXcptFilter non-C++ exception");
  check(call1("msvcr100.dll", "__C_specific_handler", 0u) == 0u,
        "wineport __C_specific_handler ContinueSearch");
  check(call1("msvcr120.dll", "__dllonexit", 0x1234u) == 0x1234u,
        "wineport __dllonexit returns func");
  check(call1("msvcr120.dll", "??1type_info@@UAE@XZ", 0u) == 0u,
        "wineport type_info dtor no-op");

  // Formatted IO.
  {
    // _snprintf(buf, 64, "%d-%s", 7, "x") -> "7-x", returns 3.
    uint32_t dst = scratch;
    scratch += 128;
    uint32_t fmt_va = guest_str("%d-%s");
    uint32_t s_va = guest_str("x");
    uint32_t a[5] = {dst, 64, fmt_va, 7, s_va};
    uint32_t n = call("msvcr80.dll", "_snprintf", a, 5);
    if (!(n == 3u && strcmp((const char*)(ctx.mem.base + dst), "7-x") == 0)) {
      fprintf(stderr, "wineport _snprintf debug: n=%u buf='%s'\n", n,
              (const char*)(ctx.mem.base + dst));
    }
    check(n == 3u && strcmp((const char*)(ctx.mem.base + dst), "7-x") == 0,
          "wineport _snprintf");
  }
  {
    // _snprintf truncated: MS returns -1, no NUL terminator, first cap
    // bytes copied.
    uint32_t dst2 = scratch;
    scratch += 128;
    uint32_t fmt2 = guest_str("%d-%s");
    uint32_t s2 = guest_str("xxxxxxxxxx");
    uint32_t a2[5] = {dst2, 4, fmt2, 7, s2};
    uint32_t n2 = call("msvcr80.dll", "_snprintf", a2, 5);
    check(n2 == (uint32_t)-1 && memcmp(ctx.mem.base + dst2, "7-xx", 4) == 0,
          "wineport _snprintf truncated is -1");
  }
  {
    // _snprintf with a >8K expansion: heap fallback, full output, NUL.
    char big_host[9010];
    memset(big_host, 'A', 9000);
    big_host[9000] = 0;
    uint32_t big_va = guest_str(big_host);
    uint32_t dst3 = scratch;
    scratch += 10000;
    uint32_t fmt3 = guest_str("%s");
    uint32_t a3[4] = {dst3, 10000, fmt3, big_va};
    uint32_t n3 = call("msvcr80.dll", "_snprintf", a3, 4);
    check(n3 == 9000u && memcmp(ctx.mem.base + dst3, big_host, 9000) == 0 &&
              ctx.mem.base[dst3 + 9000] == 0,
          "wineport _snprintf large output");
  }
  {
    // sscanf("42 hello", "%d %s", &n, buf) -> 2, n == 42.
    uint32_t str_va = guest_str("42 hello");
    uint32_t fmt_va = guest_str("%d %s");
    uint32_t n_va = scratch;
    scratch += 16;
    uint32_t buf_va = scratch;
    scratch += 64;
    uint32_t a[4] = {str_va, fmt_va, n_va, buf_va};
    uint32_t r = call("msvcr100.dll", "sscanf", a, 4);
    check(r == 2u && (int32_t)x86_mem_read32(&ctx, n_va) == 42 &&
              strcmp((const char*)(ctx.mem.base + buf_va), "hello") == 0,
          "wineport sscanf");
  }
  {
    // localeconv -> decimal_point ".".
    uint32_t lc = call1("msvcr80.dll", "localeconv", 0u);
    uint32_t dp = lc ? x86_mem_read32(&ctx, lc) : 0;
    check(lc != 0 && dp != 0 && strcmp((const char*)(ctx.mem.base + dp), ".") == 0,
          "wineport localeconv decimal_point");
  }

  // File IO (Monaco msvcr100): _open / _read / _filelength / _fstat64 /
  // _lseeki64 / _fileno / _get_osfhandle / _setmode / fgetc / fgets / feof.
  // The file lives in the test's cwd (relative path, VFS-resolved).
  const char* kFile = "wineport-test.txt";
  {
    FILE* f = fopen(kFile, "wb");
    check(f != nullptr, "wineport test file created");
    if (f) {
      fwrite("hello", 1, 5, f);
      fclose(f);
    }
  }
  uint32_t path_va = guest_str(kFile);
  uint32_t fd = call("msvcr100.dll", "_open", (uint32_t[]){path_va, 0, 0}, 3);
  check(fd != (uint32_t)-1 && fd >= 3u, "wineport _open");
  if (fd != (uint32_t)-1) {
    uint32_t fl = call1("msvcr100.dll", "_filelength", fd);
    check(fl == 5u, "wineport _filelength");
    uint32_t buf_va = scratch;
    scratch += 64;
    uint32_t n = call("msvcr100.dll", "_read", (uint32_t[]){fd, buf_va, 5}, 3);
    check(n == 5u && memcmp(ctx.mem.base + buf_va, "hello", 5) == 0,
          "wineport _read");
    // _lseeki64(fd, 0, 0) -> 0.
    {
      uint32_t a[4] = {fd, 0, 0, 0};
      uint32_t lo = call("msvcr100.dll", "_lseeki64", a, 4);
      int64_t pos = (int64_t)((uint64_t)lo | ((uint64_t)ctx.regs.edx << 32));
      check(pos == 0, "wineport _lseeki64 to 0");
    }
    uint32_t st_va = scratch;
    scratch += 128;
    check(call2("msvcr100.dll", "_fstat64", fd, st_va) == 0u,
          "wineport _fstat64 rc");
    // _stat64 st_size is at offset 24 (after dev/ino/mode/nlink/uid/gid/rdev).
    {
      int64_t sz = (int64_t)((uint64_t)x86_mem_read32(&ctx, st_va + 24) |
                             ((uint64_t)x86_mem_read32(&ctx, st_va + 28) << 32));
      check(sz == 5, "wineport _fstat64 st_size");
    }
    uint32_t h = call1("msvcr100.dll", "_get_osfhandle", fd);
    check(h != (uint32_t)-1, "wineport _get_osfhandle");
    // Opened with oflags 0 -> mode is the bridge _fmode (_O_BINARY 0x8000).
    check(call2("msvcr100.dll", "_setmode", fd, 0x4000u) == 0x8000u,
          "wineport _setmode returns old _O_BINARY");
    check(call2("msvcr100.dll", "_setmode", fd, 0x8000u) == 0x4000u,
          "wineport _setmode round-trips _O_TEXT");
    // _fdopen + fgetc + fgets + feof.
    uint32_t mode_va = guest_str("r");
    uint32_t fp = call2("msvcr100.dll", "_fdopen", fd, mode_va);
    check(fp != 0u, "wineport _fdopen");
    if (fp) {
      check(call1("msvcr100.dll", "_fileno", fp) == fd, "wineport _fileno");
      check(call1("msvcr100.dll", "feof", fp) == 0u, "wineport feof false at open");
      check(call1("msvcr100.dll", "fgetc", fp) == (uint32_t)'h', "wineport fgetc");
      uint32_t lb = scratch;
      scratch += 64;
      uint32_t r = call("msvcr100.dll", "fgets", (uint32_t[]){lb, 16, fp}, 3);
      check(r == lb && strcmp((const char*)(ctx.mem.base + lb), "ello") == 0,
            "wineport fgets");
      // All 5 bytes consumed: fgets hit EOF, so feof is now true.
      check(call1("msvcr100.dll", "feof", fp) != 0u, "wineport feof true at EOF");
      check(call1("msvcr100.dll", "fflush", fp) == 0u, "wineport fflush");
    }
  }
  remove(kFile);
  // _open on a missing file fails with -1.
  {
    uint32_t m = guest_str("wineport-no-such-file.txt");
    check(call("msvcr100.dll", "_open", (uint32_t[]){m, 0, 0}, 3) == (uint32_t)-1,
          "wineport _open missing file is -1");
  }
  check(call2("msvcr100.dll", "_chmod", guest_str("wineport-test.txt"), 0) == (uint32_t)-1,
        "wineport _chmod missing file is -1");
  remove("wineport-test-dir");  // stale dir from an interrupted run
  check(call1("msvcr100.dll", "_mkdir", guest_str("wineport-test-dir")) == 0u,
        "wineport _mkdir");
  remove("wineport-test-dir");
}

// Wine-port module 2 regression: msvcp140 iostream/locale/MP core (PE64 bridge
// table + synthesized vtables/vbtables + PE32 trap lane).
static void test_wineport_msvcp140() {
  // ---- 1. PE64 symbol resolution across all 38 telemetry + core symbols ----
  static const char* const k_syms_38[] = {
      "??0?$basic_ios@DU?$char_traits@D@std@@@std@@IAE@XZ",
      "??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@std@@@Z",
      "??0?$basic_istream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z",
      "??0?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z",
      "??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z",
      "??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z",
      "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@N@Z",
      "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@P6AAAVios_base@1@AAV21@@Z@Z",
      "?_Lock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAEXXZ",
      "?_MP_Add@std@@YAXQEA_K_K@Z",
      "?_MP_Get@std@@YA_KQEA_K@Z",
      "?_MP_Mul@std@@YAXQEA_K_K1@Z",
      "?_MP_Rem@std@@YAXQEA_K_K@Z",
      "?_Osfx@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEXXZ",
      "?_Unlock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAEXXZ",
      "?_Xlength_error@std@@YAXPBD@Z",
      "?_Xlength_error@std@@YAXPEBD@Z",
      "?clear@?$basic_ios@DU?$char_traits@D@std@@@std@@QAEXH_N@Z",
      "?flush@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV12@XZ",
      "?imbue@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEXABVlocale@2@@Z",
      "?in@?$codecvt@DDU_Mbstatet@@@std@@QBEHAAU_Mbstatet@@PBD1AAPBDPAD3AAPAD@Z",
      "?out@?$codecvt@DDU_Mbstatet@@@std@@QBEHAAU_Mbstatet@@PBD1AAPBDPAD3AAPAD@Z",
      "?pbackfail@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHH@Z",
      "?rdbuf@?$basic_ios@DU?$char_traits@D@std@@@std@@QEBAPEAV?$basic_streambuf@DU?$char_traits@D@std@@@std@@XZ",
      "?read@?$basic_istream@DU?$char_traits@D@std@@@std@@QAEAAV12@PAD_J@Z",
      "?seekg@?$basic_istream@DU?$char_traits@D@std@@@std@@QAEAAV12@_JH@Z",
      "?seekoff@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE?AV?$fpos@U_Mbstatet@@@2@_JHH@Z",
      "?seekpos@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE?AV?$fpos@U_Mbstatet@@@2@V32@H@Z",
      "?setbuf@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEPAV12@PAD_J@Z",
      "?setprecision@std@@YA?AU?$_Smanip@_J@1@_J@Z",
      "?setstate@?$basic_ios@DU?$char_traits@D@std@@@std@@QAEXH_N@Z",
      "?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHD@Z",
      "?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAE_JPBD_J@Z",
      "?sync@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHXZ",
      "?tellg@?$basic_istream@DU?$char_traits@D@std@@@std@@QAE?AV?$fpos@U_Mbstatet@@@2@XZ",
      "?tie@?$basic_ios@DU?$char_traits@D@std@@@std@@QEBAPEAV?$basic_ostream@DU?$char_traits@D@std@@@std@@XZ",
      "?uflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHXZ",
      "?write@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV12@PBD_J@Z",
  };
  for (const char* s : k_syms_38) {
    check(resolve_fn<void*>("msvcp140.dll", s) != nullptr, s);
  }

  // ---- 2. PE64 stub->real upgrade check + streambuf/ios/istream/ostream/iostream ----
  auto sb_ctor = resolve_fn<void*(TRT_GUEST_ABI*)(void*)>(
      "msvcp140.dll", "??0?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAA@XZ");
  auto sb_dtor = resolve_fn<void*(TRT_GUEST_ABI*)(void*)>(
      "msvcp140.dll", "??1?$basic_streambuf@DU?$char_traits@D@std@@@std@@UEAA@XZ");
  auto sb_setg = resolve_fn<void(TRT_GUEST_ABI*)(void*, char*, char*, char*)>(
      "msvcp140.dll", "?setg@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXPEAD00@Z");
  auto sb_setp = resolve_fn<void(TRT_GUEST_ABI*)(void*, char*, char*, char*)>(
      "msvcp140.dll", "?setp@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXPEAD00@Z");
  auto sb_sputc = resolve_fn<i32(TRT_GUEST_ABI*)(void*, char)>(
      "msvcp140.dll", "?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHD@Z");
  auto sb_sputn = resolve_fn<i64(TRT_GUEST_ABI*)(void*, const char*, i64)>(
      "msvcp140.dll", "?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAA_JPEBD_J@Z");
  auto sb_xsgetn = resolve_fn<i64(TRT_GUEST_ABI*)(void*, char*, i64)>(
      "msvcp140.dll", "?xsgetn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JPEAD_J@Z");
  auto sb_xsputn = resolve_fn<i64(TRT_GUEST_ABI*)(void*, const char*, i64)>(
      "msvcp140.dll", "?xsputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JPEBD_J@Z");
  auto sb_seekoff = resolve_fn<void*(TRT_GUEST_ABI*)(void*, void*, i64, i32, i32)>(
      "msvcp140.dll", "?seekoff@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA?AV?$fpos@U_Mbstatet@@@2@_JHH@Z");
  auto sb_seekpos = resolve_fn<void*(TRT_GUEST_ABI*)(void*, void*, const void*, i32)>(
      "msvcp140.dll", "?seekpos@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA?AV?$fpos@U_Mbstatet@@@2@V32@H@Z");
  auto sb_gnavail = resolve_fn<i64(TRT_GUEST_ABI*)(void*)>(
      "msvcp140.dll", "?_Gnavail@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBA_JXZ");
  auto sb_pnavail = resolve_fn<i64(TRT_GUEST_ABI*)(void*)>(
      "msvcp140.dll", "?_Pnavail@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBA_JXZ");

  alignas(8) u8 sb_mem[128]{};
  check(sb_ctor && sb_ctor(sb_mem) == sb_mem, "msvcp140 PE64 sb ctor");
  u64 sb_vtbl = 0, sb_prbuf = 0, sb_loc = 0;
  memcpy(&sb_vtbl, sb_mem + 0, 8);
  memcpy(&sb_prbuf, sb_mem + 24, 8);
  memcpy(&sb_loc, sb_mem + 96, 8);
  check(sb_vtbl != 0 && sb_prbuf != 0 && sb_loc != 0,
        "msvcp140 PE64 sb ctor initializes real vtable, indirect ptrs, and locale");

  char wbuf[64]{};
  char rbuf[32] = "hello world!";
  sb_setp(sb_mem, wbuf, wbuf, wbuf + 32);
  sb_setg(sb_mem, rbuf, rbuf, rbuf + 12);
  check(sb_sputc(sb_mem, 'A') == 'A' && sb_sputn(sb_mem, "BC", 2) == 2 &&
            sb_xsputn(sb_mem, "DE", 2) == 2 && memcmp(wbuf, "ABCDE", 5) == 0 &&
            sb_pnavail(sb_mem) == 27,
        "msvcp140 PE64 streambuf sputc/sputn/xsputn write into put area");
  char got[16]{};
  check(sb_xsgetn(sb_mem, got, 5) == 5 && memcmp(got, "hello", 5) == 0 &&
            sb_gnavail(sb_mem) == 7,
        "msvcp140 PE64 streambuf xsgetn reads get area and advances gptr");

  struct test_fpos { i64 off; i64 pos; i32 wchar; u16 byte; u16 state; } fpos_out{};
  sb_seekoff(sb_mem, &fpos_out, 3, 0, 1);
  check(fpos_out.off == -1, "msvcp140 PE64 base streambuf::seekoff returns invalid fpos");
  test_fpos fpos_in{5, 0, 0, 0, 0};
  sb_seekpos(sb_mem, &fpos_out, &fpos_in, 1);
  check(fpos_out.off == -1, "msvcp140 PE64 base streambuf::seekpos returns invalid fpos");

  // basic_ostream ctor + write + operator<<(double) + setprecision + flush
  auto os_ctor = resolve_fn<void*(TRT_GUEST_ABI*)(void*, void*, u8)>(
      "msvcp140.dll", "??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z");
  auto os_write = resolve_fn<void*(TRT_GUEST_ABI*)(void*, const char*, i64)>(
      "msvcp140.dll", "?write@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@PEBD_J@Z");
  auto os_dbl = resolve_fn<void*(TRT_GUEST_ABI*)(void*, double)>(
      "msvcp140.dll", "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@N@Z");
  auto os_flush = resolve_fn<void*(TRT_GUEST_ABI*)(void*)>(
      "msvcp140.dll", "?flush@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@XZ");
  auto ios_rdbuf = resolve_fn<void*(TRT_GUEST_ABI*)(void*)>(
      "msvcp140.dll", "?rdbuf@?$basic_ios@DU?$char_traits@D@std@@@std@@QEBAPEAV?$basic_streambuf@DU?$char_traits@D@std@@@2@XZ");
  auto ios_dtor = resolve_fn<void*(TRT_GUEST_ABI*)(void*)>(
      "msvcp140.dll", "??1?$basic_ios@DU?$char_traits@D@std@@@std@@UEAA@XZ");
  auto setprec = resolve_fn<void*(TRT_GUEST_ABI*)(void*, i64)>(
      "msvcp140.dll", "?setprecision@std@@YA?AU?$_Smanip@_J@1@_J@Z");

  alignas(8) u8 os_mem[128]{};
  check(os_ctor && os_ctor(os_mem, sb_mem, 0) == os_mem, "msvcp140 PE64 ostream ctor");
  u64 os_vb = 0;
  memcpy(&os_vb, os_mem, 8);
  check(os_vb != 0 && ios_rdbuf(os_mem + 16) == sb_mem,
        "msvcp140 PE64 ostream ctor initializes vbtable + basic_ios state (stub->real upgrade)");

  struct test_smanip { void (TRT_GUEST_ABI* pfun)(void*, i64); i64 arg; } manip{};
  setprec(&manip, 3);
  check(manip.pfun != nullptr && manip.arg == 3, "msvcp140 PE64 setprecision returns manipulator");
  manip.pfun(os_mem + 16, manip.arg);
  i64 os_prec = 0;
  memcpy(&os_prec, os_mem + 16 + 32, 8);
  check(os_prec == 3, "msvcp140 PE64 setprecision applies precision=3 to ios_base");

  sb_setp(sb_mem, wbuf, wbuf, wbuf + sizeof(wbuf));
  memset(wbuf, 0, sizeof(wbuf));
  os_write(os_mem, "v=", 2);
  os_dbl(os_mem, 3.25);
  os_flush(os_mem);
  check(strcmp(wbuf, "v=3.25") == 0, "msvcp140 PE64 ostream write + operator<<(double)");

  // basic_istream + custom streambuf override verifying vcall_sb_seekoff/xsgetn
  static void* g_custom_sb_base_vtbl[15]{};
  auto copy_vtbl_and_override = [&]() {
    void** base_vt = reinterpret_cast<void**>(static_cast<uintptr_t>(sb_vtbl));
    for (int i = 0; i < 15; ++i) g_custom_sb_base_vtbl[i] = base_vt[i];
  };
  copy_vtbl_and_override();
  struct custom_seek_fn {
    // A real derived streambuf owns its position: seekoff must move it, or
    // tellg (seekoff(0, cur)) can never observe an earlier seekg.
    static void* TRT_GUEST_ABI seekoff(void*, void* ret, i64 off, i32 way, i32) {
      static i64 pos = 0;  // 10-byte get area (is_src), seekdir beg=0 cur=1 end=2
      if (way == 0) pos = off;
      else if (way == 1) pos += off;
      else if (way == 2) pos = 10 + off;
      auto* fp = static_cast<test_fpos*>(ret);
      fp->off = pos;
      fp->pos = pos;
      fp->wchar = 0;
      fp->byte = 0;
      fp->state = 0;
      return ret;
    }
  };
  g_custom_sb_base_vtbl[10] = reinterpret_cast<void*>(&custom_seek_fn::seekoff);
  alignas(8) u8 custom_sb[128]{};
  sb_ctor(custom_sb);
  void* cvp = g_custom_sb_base_vtbl;
  memcpy(custom_sb, &cvp, 8);
  char is_src[16] = "0123456789";
  sb_setg(custom_sb, is_src, is_src, is_src + 10);

  auto is_ctor = resolve_fn<void*(TRT_GUEST_ABI*)(void*, void*, u8)>(
      "msvcp140.dll", "??0?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z");
  auto is_read = resolve_fn<void*(TRT_GUEST_ABI*)(void*, char*, i64)>(
      "msvcp140.dll", "?read@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@PEAD_J@Z");
  auto is_seekg = resolve_fn<void*(TRT_GUEST_ABI*)(void*, i64, i32)>(
      "msvcp140.dll", "?seekg@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@_JH@Z");
  auto is_tellg = resolve_fn<void*(TRT_GUEST_ABI*)(void*, void*)>(
      "msvcp140.dll", "?tellg@?$basic_istream@DU?$char_traits@D@std@@@std@@QAE?AV?$fpos@U_Mbstatet@@@2@XZ");

  alignas(8) u8 is_mem[128]{};
  check(is_ctor && is_ctor(is_mem, custom_sb, 0) == is_mem, "msvcp140 PE64 istream ctor");
  char is_dst[8]{};
  is_read(is_mem, is_dst, 4);
  i64 gcount = 0;
  memcpy(&gcount, is_mem + 8, 8);
  check(memcmp(is_dst, "0123", 4) == 0 && gcount == 4, "msvcp140 PE64 istream read");
  is_seekg(is_mem, 7, 0);
  test_fpos tg{};
  is_tellg(is_mem, &tg);
  check(tg.off == 7, "msvcp140 PE64 istream seekg/tellg dispatches through guest vcall override");

  // basic_iostream ctor: base1 at +0, base2 at +16, shared basic_ios at +32
  auto ios_strm_ctor = resolve_fn<void*(TRT_GUEST_ABI*)(void*, void*, i32)>(
      "msvcp140.dll", "??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z");
  alignas(8) u8 iostr_mem[160]{};
  check(ios_strm_ctor && ios_strm_ctor(iostr_mem, custom_sb, 1) == iostr_mem,
        "msvcp140 PE64 basic_iostream ctor");
  u64 vb1 = 0, vb2 = 0;
  memcpy(&vb1, iostr_mem, 8);
  memcpy(&vb2, iostr_mem + 16, 8);
  const i32 d1 = vb1 ? reinterpret_cast<const i32*>(static_cast<uintptr_t>(vb1))[1] : -1;
  const i32 d2 = vb2 ? reinterpret_cast<const i32*>(static_cast<uintptr_t>(vb2))[1] : -1;
  check(d1 == 32 && d2 == 16 && ios_rdbuf(iostr_mem + 32) == custom_sb,
        "msvcp140 PE64 basic_iostream shares basic_ios at +32 from both base1(+0) and base2(+16)");

  ios_dtor(os_mem + 16);
  ios_dtor(is_mem + 24);
  ios_dtor(iostr_mem + 32);
  sb_dtor(sb_mem);
  sb_dtor(custom_sb);

  // Vector-deleting dtor (??_E) destroys the basic_ios SUBOBJECT: the dtor must
  // adjust through the vbtable, not free fmtflags/precision as heap pointers.
  // Poison fmtflags (basic_ios+24) and _Wide (basic_ios+40) with values that
  // would crash a wrong-offset dtor (it would free them as pointers).
  auto is_vdtor = resolve_fn<void*(TRT_GUEST_ABI*)(void*, u32)>(
      "msvcp140.dll", "??_E?$basic_istream@DU?$char_traits@D@std@@@std@@UEAAPEAXI@Z");
  auto os_vdtor = resolve_fn<void*(TRT_GUEST_ABI*)(void*, u32)>(
      "msvcp140.dll", "??_E?$basic_ostream@DU?$char_traits@D@std@@@std@@UEAAPEAXI@Z");
  check(is_vdtor != nullptr && os_vdtor != nullptr, "msvcp140 PE64 ??_E resolves");
  alignas(8) u8 vd_sb[128]{};
  alignas(8) u8 vd_is[128]{};
  alignas(8) u8 vd_os[128]{};
  check(sb_ctor && sb_ctor(vd_sb) == vd_sb, "msvcp140 PE64 vdtor sb ctor");
  check(is_ctor && is_ctor(vd_is, vd_sb, 0) == vd_is, "msvcp140 PE64 vdtor istream ctor");
  check(os_ctor && os_ctor(vd_os, vd_sb, 0) == vd_os, "msvcp140 PE64 vdtor ostream ctor");
  {
    u64 vb = 0;
    memcpy(&vb, vd_is, 8);
    const i32 disp = vb ? *reinterpret_cast<const i32*>(static_cast<uintptr_t>(vb) + 4) : -1;
    check(disp == 24, "msvcp140 PE64 vdtor istream vbtable disp is 24");
    memcpy(&vb, vd_os, 8);
    const i32 odisp = vb ? *reinterpret_cast<const i32*>(static_cast<uintptr_t>(vb) + 4) : -1;
    check(odisp == 16, "msvcp140 PE64 vdtor ostream vbtable disp is 16");
    i64 chcount_before = 0;
    memcpy(&chcount_before, vd_is + 8, 8);
    const i32 poison_fmt = 0x1234;
    const i64 poison_wide = 0x00000000DEADBEEFLL;
    memcpy(vd_is + 24 + 24, &poison_fmt, 4);    // basic_ios(+24)+fmtflags(+24)
    memcpy(vd_is + 24 + 40, &poison_wide, 8);   // basic_ios(+24)+_Wide(+40)
    memcpy(vd_os + 16 + 24, &poison_fmt, 4);    // basic_ios(+16)+fmtflags(+24)
    memcpy(vd_os + 16 + 40, &poison_wide, 8);   // basic_ios(+16)+_Wide(+40)
    check(is_vdtor(vd_is, 0) == vd_is, "msvcp140 PE64 ??_E istream flags=0");
    check(os_vdtor(vd_os, 0) == vd_os, "msvcp140 PE64 ??_E ostream flags=0");
    i32 fmt_after = 0;
    i64 wide_after = 0, chcount_after = 0;
    memcpy(&fmt_after, vd_is + 24 + 24, 4);
    memcpy(&wide_after, vd_is + 24 + 40, 8);
    memcpy(&chcount_after, vd_is + 8, 8);
    check(fmt_after == 0x1234 && wide_after == 0x00000000DEADBEEFLL &&
              chcount_after == chcount_before,
          "msvcp140 PE64 ??_E destroys basic_ios at +24, leaves derived state alone");
    memcpy(&fmt_after, vd_os + 16 + 24, 4);
    memcpy(&wide_after, vd_os + 16 + 40, 8);
    check(fmt_after == 0x1234 && wide_after == 0x00000000DEADBEEFLL,
          "msvcp140 PE64 ??_E ostream destroys basic_ios at +16");
  }
  if (sb_dtor) sb_dtor(vd_sb);

  // codecvt<char, char, _Mbstatet> in/out
  auto cv_in = resolve_fn<i32(TRT_GUEST_ABI*)(void*, void*, const char*, const char*, const char**, char*, char*, char**)>(
      "msvcp140.dll", "?in@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEAD3AEAPEAD@Z");
  auto cv_out = resolve_fn<i32(TRT_GUEST_ABI*)(void*, void*, const char*, const char*, const char**, char*, char*, char**)>(
      "msvcp140.dll", "?out@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEAD3AEAPEAD@Z");
  const char src_cv[] = "abc";
  char dst_cv[8]{};
  const char* fnext = nullptr;
  char* tnext = nullptr;
  u64 mbst = 0;
  check(cv_in && cv_in(nullptr, &mbst, src_cv, src_cv + 3, &fnext, dst_cv, dst_cv + 8, &tnext) == 3 &&
            fnext == src_cv && tnext == dst_cv,
        "msvcp140 PE64 codecvt::in returns noconv(3) per Wine locale.c:3364");
  fnext = nullptr;
  tnext = nullptr;
  check(cv_out && cv_out(nullptr, &mbst, src_cv, src_cv + 3, &fnext, dst_cv, dst_cv + 8, &tnext) == 3 &&
            fnext == src_cv && tnext == dst_cv,
        "msvcp140 PE64 codecvt::out returns noconv(3) per Wine locale.c:3402");

  // _MP_* arithmetic vectors
  auto mp_mul = resolve_fn<void(TRT_GUEST_ABI*)(u64*, u64, u64)>(
      "msvcp140.dll", "?_MP_Mul@std@@YAXQEA_K_K1@Z");
  auto mp_add = resolve_fn<void(TRT_GUEST_ABI*)(u64*, u64)>(
      "msvcp140.dll", "?_MP_Add@std@@YAXQEA_K_K@Z");
  auto mp_rem = resolve_fn<void(TRT_GUEST_ABI*)(u64*, u64)>(
      "msvcp140.dll", "?_MP_Rem@std@@YAXQEA_K_K@Z");
  auto mp_get = resolve_fn<u64(TRT_GUEST_ABI*)(const u64*)>(
      "msvcp140.dll", "?_MP_Get@std@@YA_KQEA_K@Z");
  u64 arr[5]{};
  mp_mul(arr, 0x100000002ULL, 0x300000004ULL);
  check(arr[0] == 8ULL && arr[1] == 10ULL && arr[2] == 3ULL && arr[3] == 0ULL && arr[4] == 0ULL,
        "msvcp140 _MP_Mul 64x64->128 limbs");
  mp_add(arr, 5ULL);
  check(arr[0] == 13ULL && arr[1] == 10ULL && arr[2] == 3ULL, "msvcp140 _MP_Add carry");
  mp_rem(arr, 1000000007ULL);
  const unsigned __int128 exact =
      (static_cast<unsigned __int128>(0x100000002ULL) * 0x300000004ULL + 5ULL) % 1000000007ULL;
  check(mp_get(arr) == static_cast<u64>(exact), "msvcp140 _MP_Rem + _MP_Get exact 128-bit mod");

  // _Xlength_error throw path (PE64)
  auto xlen = resolve_fn<void(TRT_GUEST_ABI*)(const char*)>(
      "msvcp140.dll", "?_Xlength_error@std@@YAXPEBD@Z");
  std::vector<std::string> xl_logs;
  g_capture_logs = &xl_logs;
  if (xlen) xlen("vec_overflow");
  g_capture_logs = nullptr;
  bool saw_xlen = false, saw_cxx = false;
  for (const auto& l : xl_logs) {
    if (l.find("_Xlength_error(vec_overflow)") != std::string::npos) saw_xlen = true;
    if (l.find("_CxxThrowException") != std::string::npos) saw_cxx = true;
  }
  check(saw_xlen && saw_cxx, "msvcp140 PE64 _Xlength_error logs and routes through _CxxThrowException");

  // ---- 2b. Run 34: Geometry Dash MSVCP140 gap batch (32 symbols + 2 iostream forms) ----
  static const char* const k_syms_gd34[] = {
      "??0_Lockit@std@@QEAA@H@Z",
      "??1_Lockit@std@@QEAA@XZ",
      "??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@AEAF@Z",
      "??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@P6AAEAVios_base@1@AEAV21@Z@Z",
      "?_Getcat@?$codecvt@DDU_Mbstatet@@@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z",
      "?always_noconv@codecvt_base@std@@QEBA_NXZ",
      "?unshift@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEAD1AEAPEAD@Z",
      "?id@?$codecvt@DDU_Mbstatet@@@std@@2V0locale@2@A",
      "?_Getgloballocale@locale@std@@CAPEAV_Locimp@12@XZ",
      "?_Id_cnt@id@locale@std@@0HA",
      "?_Throw_Cpp_error@std@@YAXH@Z",
      "?_Xout_of_range@std@@YAXPEBD@Z",
      "?clear@?$basic_ios@_WU?$char_traits@_W@std@@@std@@QEAAXH_N@Z",
      "?eof@ios_base@std@@QEBA_NXZ",
      "?fail@ios_base@std@@QEBA_NXZ",
      "?good@ios_base@std@@QEBA_NXZ",
      "?flags@ios_base@std@@QEBAHXZ",
      "?width@ios_base@std@@QEAA_J_J@Z",
      "?width@ios_base@std@@QEBA_JXZ",
      "?setf@ios_base@std@@QEAAHHH@Z",
      "?gcount@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEBA_JXZ",
      "?read@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@PEA_W_J@Z",
      "?seekg@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@_JH@Z",
      "?seekg@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@V?$fpos@U_Mbstatet@@@2@@Z",
      "?tellg@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA?AV?$fpos@U_Mbstatet@@@2@XZ",
      "?write@?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@PEB_W_J@Z",
      "_Cnd_do_broadcast_at_thread_exit",
      "_Mtx_lock",
      "_Mtx_unlock",
      "_Thrd_id",
      "_Thrd_join",
      "??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z",
      "??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N1@Z",
  };
  for (const char* s : k_syms_gd34) {
    check(resolve_fn<void*>("msvcp140.dll", s) != nullptr, s);
  }
  check(resolve_fn<void*>("vcruntime140.dll", "__RTDynamicCast") != nullptr,
        "vcruntime140.dll __RTDynamicCast resolves");

  // ios_base state accessors (run34 group 7). Fresh ostream; its basic_ios
  // sits at +16 (ostream vbtable disp 16).
  alignas(8) u8 ib_sb[128]{};
  alignas(8) u8 ib_os[128]{};
  check(sb_ctor && sb_ctor(ib_sb) == ib_sb, "run34 ios_base sb ctor");
  check(os_ctor && os_ctor(ib_os, ib_sb, 0) == ib_os, "run34 ios_base ostream ctor");
  void* ib = ib_os + 16;
  auto ios_eof = resolve_fn<u8(TRT_GUEST_ABI*)(void*)>("msvcp140.dll", "?eof@ios_base@std@@QEBA_NXZ");
  auto ios_fail = resolve_fn<u8(TRT_GUEST_ABI*)(void*)>("msvcp140.dll", "?fail@ios_base@std@@QEBA_NXZ");
  auto ios_good = resolve_fn<u8(TRT_GUEST_ABI*)(void*)>("msvcp140.dll", "?good@ios_base@std@@QEBA_NXZ");
  auto ios_flags = resolve_fn<i32(TRT_GUEST_ABI*)(void*)>("msvcp140.dll", "?flags@ios_base@std@@QEBAHXZ");
  auto ios_width_get = resolve_fn<i64(TRT_GUEST_ABI*)(void*)>("msvcp140.dll", "?width@ios_base@std@@QEBA_JXZ");
  auto ios_width_set = resolve_fn<i64(TRT_GUEST_ABI*)(void*, i64)>("msvcp140.dll", "?width@ios_base@std@@QEAA_J_J@Z");
  auto ios_setf = resolve_fn<i32(TRT_GUEST_ABI*)(void*, i32, i32)>("msvcp140.dll", "?setf@ios_base@std@@QEAAHHH@Z");
  auto ios_clear = resolve_fn<void(TRT_GUEST_ABI*)(void*, i32, u8)>(
      "msvcp140.dll", "?clear@?$basic_ios@DU?$char_traits@D@std@@@std@@QEAAXH_N@Z");
  check(ios_eof && ios_fail && ios_good && ios_flags && ios_width_get && ios_width_set &&
            ios_setf && ios_clear,
        "run34 ios_base accessors resolve");
  if (ios_eof && ios_fail && ios_good && ios_flags && ios_width_get && ios_width_set &&
      ios_setf && ios_clear) {
    check(ios_good(ib) == 1 && ios_eof(ib) == 0 && ios_fail(ib) == 0,
          "run34 ios_base good on fresh stream");
    check(ios_flags(ib) == 0x201, "run34 ios_base flags skipws|dec on fresh stream");
    check(ios_width_get(ib) == 0 && ios_width_set(ib, 5) == 0 && ios_width_get(ib) == 5,
          "run34 ios_base width set/get round-trip");
    check(ios_setf(ib, 0x80, 0x1C0) == 0x201 && ios_flags(ib) == 0x281,
          "run34 ios_base setf right/adjustfield");
    ios_clear(ib, 2, 0);
    check(ios_fail(ib) == 1 && ios_good(ib) == 0 && ios_eof(ib) == 0,
          "run34 ios_base failbit state");
    ios_clear(ib, 1, 0);
    check(ios_eof(ib) == 1 && ios_fail(ib) == 0, "run34 ios_base eofbit state");
    ios_clear(ib, 4, 0);
    check(ios_fail(ib) == 1 && ios_good(ib) == 0, "run34 ios_base badbit state");
    ios_clear(ib, 0, 0);
    check(ios_good(ib) == 1, "run34 ios_base clear restores good");
  }
  if (ios_dtor) ios_dtor(ib);
  if (sb_dtor) sb_dtor(ib_sb);

  // wchar istream/ostream round-trip (run34 groups 6, 8, 9). A
  // basic_streambuf<wchar_t> shares the char layout (counts in wchar
  // ELEMENTS); the char sb ctor initializes it, and the wchar get/put areas
  // are laid out directly into the inline fields (the ctor's init_empty
  // already points the indirect ptrs at them). The char istream/ostream
  // ctors build the wchar objects: the layouts are identical.
  // 64-bit basic_streambuf offsets: rbuf=8 wbuf=16 rpos=40 wpos=48 rsize=72 wsize=76.
  auto wsb_setg = [](u8* sb, u16* first, u16* next, u16* last) {
    memcpy(sb + 8, &first, 8);   // _Gfirst
    memcpy(sb + 40, &next, 8);   // _Gnext
    const i32 cnt = (i32)(last - next);
    memcpy(sb + 72, &cnt, 4);    // _Gcount (wchar ELEMENTS)
  };
  auto wsb_setp = [](u8* sb, u16* first, u16* next, u16* last) {
    memcpy(sb + 16, &first, 8);  // _Pfirst
    memcpy(sb + 48, &next, 8);   // _Pnext
    const i32 cnt = (i32)(last - next);
    memcpy(sb + 76, &cnt, 4);    // _Pcount (wchar ELEMENTS)
  };
  auto is_read_w = resolve_fn<void*(TRT_GUEST_ABI*)(void*, u16*, i64)>(
      "msvcp140.dll", "?read@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@PEA_W_J@Z");
  auto is_seekg_w = resolve_fn<void*(TRT_GUEST_ABI*)(void*, i64, i32)>(
      "msvcp140.dll", "?seekg@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@_JH@Z");
  auto is_seekg_fpos_w = resolve_fn<void*(TRT_GUEST_ABI*)(void*, const void*)>(
      "msvcp140.dll", "?seekg@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@V?$fpos@U_Mbstatet@@@2@@Z");
  auto is_tellg_w = resolve_fn<void*(TRT_GUEST_ABI*)(void*, void*)>(
      "msvcp140.dll", "?tellg@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA?AV?$fpos@U_Mbstatet@@@2@XZ");
  auto is_gcount_w = resolve_fn<i64(TRT_GUEST_ABI*)(void*)>(
      "msvcp140.dll", "?gcount@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEBA_JXZ");
  auto os_write_w = resolve_fn<void*(TRT_GUEST_ABI*)(void*, const u16*, i64)>(
      "msvcp140.dll", "?write@?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@PEB_W_J@Z");
  auto ios_clear_w = resolve_fn<void(TRT_GUEST_ABI*)(void*, i32, u8)>(
      "msvcp140.dll", "?clear@?$basic_ios@_WU?$char_traits@_W@std@@@std@@QEAAXH_N@Z");
  check(is_read_w && is_seekg_w && is_seekg_fpos_w && is_tellg_w && is_gcount_w && os_write_w &&
            ios_clear_w,
        "run34 wchar stream symbols resolve");
  alignas(8) u8 wis_sb[128]{};
  check(sb_ctor && sb_ctor(wis_sb) == wis_sb, "run34 wchar sb ctor");
  u16 wsrc[16] = {'h', 'e', 'l', 'l', 'o', ' ', 'w', 'o', 'r', 'l', 'd'};
  wsb_setg(wis_sb, wsrc, wsrc, wsrc + 10);
  alignas(8) u8 wis_mem[128]{};
  check(is_ctor && is_ctor(wis_mem, wis_sb, 0) == wis_mem,
        "run34 wchar istream ctor (char ctor, identical layout)");
  u16 wdst[8]{};
  if (is_read_w) is_read_w(wis_mem, wdst, 5);
  i64 wgcount = 0;
  memcpy(&wgcount, wis_mem + 8, 8);
  check(is_gcount_w && is_gcount_w(wis_mem) == 5 && wgcount == 5 && wdst[0] == 'h' &&
            wdst[4] == 'o',
        "run34 wchar istream read + gcount (5 wchars)");
  // wchar seekg/tellg through a guest seekoff override (same shape as the char test)
  static void* g_wcustom_sb_base_vtbl[15]{};
  {
    void** base_vt = reinterpret_cast<void**>(static_cast<uintptr_t>(sb_vtbl));
    for (int i = 0; i < 15; ++i) g_wcustom_sb_base_vtbl[i] = base_vt[i];
  }
  struct wcustom_seek_fn {
    // The derived streambuf owns its position: seekoff/seekpos must move it,
    // or tellg (seekoff(0, cur)) can never observe an earlier seekg.
    static i64& wpos() {
      static i64 pos = 0;  // 10-wchar get area (wsrc), seekdir beg=0 cur=1 end=2
      return pos;
    }
    static void* TRT_GUEST_ABI seekoff(void*, void* ret, i64 off, i32 way, i32) {
      i64& pos = wpos();
      if (way == 0) pos = off;
      else if (way == 1) pos += off;
      else if (way == 2) pos = 10 + off;
      auto* fp = static_cast<test_fpos*>(ret);
      fp->off = pos;
      fp->pos = pos;
      fp->wchar = 0;
      fp->byte = 0;
      fp->state = 0;
      return ret;
    }
    static void* TRT_GUEST_ABI seekpos(void*, void* ret, const void* pos_in, i32) {
      const auto* fp_in = static_cast<const test_fpos*>(pos_in);
      i64& pos = wpos();
      pos = fp_in ? fp_in->off : -1;
      auto* fp = static_cast<test_fpos*>(ret);
      fp->off = pos;
      fp->pos = pos;
      fp->wchar = 0;
      fp->byte = 0;
      fp->state = 0;
      return ret;
    }
  };
  g_wcustom_sb_base_vtbl[10] = reinterpret_cast<void*>(&wcustom_seek_fn::seekoff);
  g_wcustom_sb_base_vtbl[11] = reinterpret_cast<void*>(&wcustom_seek_fn::seekpos);
  void* wcvp = g_wcustom_sb_base_vtbl;
  memcpy(wis_sb, &wcvp, 8);
  if (is_seekg_w) is_seekg_w(wis_mem, 7, 0);
  test_fpos wtg{};
  if (is_tellg_w) is_tellg_w(wis_mem, &wtg);
  check(wtg.off == 7, "run34 wchar istream seekg/tellg dispatches through guest vcall override");
  test_fpos wpos_in{3, 0, 0, 0, 0};
  if (is_seekg_fpos_w) is_seekg_fpos_w(wis_mem, &wpos_in);
  if (is_tellg_w) is_tellg_w(wis_mem, &wtg);
  check(wtg.off == 3, "run34 wchar istream seekg(fpos)/tellg round-trip");
  if (ios_clear_w && ios_good && ios_fail) {
    ios_clear_w(wis_mem + 24, 2, 0);  // basic_ios at +24 (istream vbtable disp)
    check(ios_fail(wis_mem + 24) == 1, "run34 wchar basic_ios clear sets failbit");
    ios_clear_w(wis_mem + 24, 0, 0);
    check(ios_good(wis_mem + 24) == 1, "run34 wchar basic_ios clear restores good");
  }
  alignas(8) u8 wos_sb[128]{};
  check(sb_ctor && sb_ctor(wos_sb) == wos_sb, "run34 wchar ostream sb ctor");
  u16 wout[16]{};
  wsb_setp(wos_sb, wout, wout, wout + 16);
  alignas(8) u8 wos_mem[128]{};
  check(os_ctor && os_ctor(wos_mem, wos_sb, 0) == wos_mem,
        "run34 wchar ostream ctor (char ctor, identical layout)");
  const u16 wtext[] = {'v', '=', '3', '.', '2', '5'};
  if (os_write_w) os_write_w(wos_mem, wtext, 6);
  check(wout[0] == 'v' && wout[1] == '=' && wout[5] == '5',
        "run34 wchar ostream write round-trip");
  if (ios_dtor) {
    ios_dtor(wis_mem + 24);
    ios_dtor(wos_mem + 16);
  }
  if (sb_dtor) {
    sb_dtor(wis_sb);
    sb_dtor(wos_sb);
  }

  // operator>>(float) + operator>>(ios_base manipulator) (run34 group 2)
  auto is_read_float = resolve_fn<void*(TRT_GUEST_ABI*)(void*, float*)>(
      "msvcp140.dll", "??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@AEAF@Z");
  auto is_read_manip = resolve_fn<void*(TRT_GUEST_ABI*)(void*, void*)>(
      "msvcp140.dll", "??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@P6AAEAVios_base@1@AEAV21@Z@Z");
  alignas(8) u8 fl_sb[128]{};
  check(sb_ctor && sb_ctor(fl_sb) == fl_sb, "run34 op>> sb ctor");
  char fl_src[16] = "2.5";
  sb_setg(fl_sb, fl_src, fl_src, fl_src + 3);
  alignas(8) u8 fl_is[128]{};
  check(is_ctor && is_ctor(fl_is, fl_sb, 0) == fl_is, "run34 op>> istream ctor");
  float fval = 0;
  check(is_read_float && is_read_float(fl_is, &fval) == fl_is && fval == 2.5f,
        "run34 operator>>(float) parses 2.5");
  struct manip_fn {
    static void* TRT_GUEST_ABI apply(void* ios_base) {
      i64 seven = 7;
      memcpy(static_cast<u8*>(ios_base) + 40, &seven, 8);  // _Wide at +40
      return ios_base;
    }
  };
  check(is_read_manip && is_read_manip(fl_is, (void*)&manip_fn::apply) == fl_is,
        "run34 operator>>(ios_base manip) returns the stream");
  i64 fl_wide = 0;
  memcpy(&fl_wide, fl_is + 24 + 40, 8);  // basic_ios(+24) + _Wide(+40)
  check(fl_wide == 7, "run34 operator>>(ios_base manip) runs on the stream's ios_base");
  if (ios_dtor) ios_dtor(fl_is + 24);
  if (sb_dtor) sb_dtor(fl_sb);

  // _Lockit + _Mtx_* + _Thrd_* + _Cnd_do_broadcast_at_thread_exit (run34 groups 1, 10)
  auto lockit_ctor = resolve_fn<void*(TRT_GUEST_ABI*)(void*, i32)>(
      "msvcp140.dll", "??0_Lockit@std@@QEAA@H@Z");
  auto lockit_dtor = resolve_fn<void*(TRT_GUEST_ABI*)(void*)>(
      "msvcp140.dll", "??1_Lockit@std@@QEAA@XZ");
  alignas(8) u8 lk1[8]{};
  alignas(8) u8 lk2[8]{};
  check(lockit_ctor && lockit_ctor(lk1, 0) == lk1, "run34 _Lockit ctor kind 0");
  i32 lk_kind = -1;
  memcpy(&lk_kind, lk1, 4);
  check(lk_kind == 0, "run34 _Lockit stores its kind");
  check(lockit_ctor && lockit_ctor(lk2, 0) == lk2, "run34 _Lockit nests same kind (recursive)");
  check(lockit_dtor && lockit_dtor(lk2) == lk2, "run34 _Lockit inner dtor");
  check(lockit_dtor && lockit_dtor(lk1) == lk1, "run34 _Lockit outer dtor");
  // Real mutual exclusion: a second thread must block while main holds the lock.
  std::atomic<int> lk_attempting{0}, lk_acquired{0};
  alignas(8) u8 lk_main[8]{};
  if (lockit_ctor) lockit_ctor(lk_main, 2);
  std::thread lk_thr([&]() {
    lk_attempting.store(1);
    alignas(8) u8 lk_other[8]{};
    if (lockit_ctor) lockit_ctor(lk_other, 2);
    lk_acquired.store(1);
    if (lockit_dtor) lockit_dtor(lk_other);
  });
  while (lk_attempting.load() == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  check(lk_acquired.load() == 0, "run34 _Lockit blocks a second thread while held");
  if (lockit_dtor) lockit_dtor(lk_main);
  lk_thr.join();
  check(lk_acquired.load() == 1, "run34 _Lockit releases to the waiting thread");

  auto mtx_lock = resolve_fn<i32(TRT_GUEST_ABI*)(void*)>("msvcp140.dll", "_Mtx_lock");
  auto mtx_unlock = resolve_fn<i32(TRT_GUEST_ABI*)(void*)>("msvcp140.dll", "_Mtx_unlock");
  alignas(8) u8 mtx_obj[16]{};
  check(mtx_lock && mtx_lock(mtx_obj) == 0, "run34 _Mtx_lock succeeds");
  check(mtx_lock && mtx_lock(mtx_obj) == 0, "run34 _Mtx_lock recurses on the same thread");
  check(mtx_unlock && mtx_unlock(mtx_obj) == 0, "run34 _Mtx_unlock once");
  check(mtx_unlock && mtx_unlock(mtx_obj) == 0, "run34 _Mtx_unlock twice");
  check(mtx_lock && mtx_lock(nullptr) != 0, "run34 _Mtx_lock null fails honestly");
  check(mtx_unlock && mtx_unlock(nullptr) != 0, "run34 _Mtx_unlock null fails honestly");
  std::atomic<int> mtx_took{0};
  std::thread mtx_thr([&]() {
    if (mtx_lock && mtx_lock(mtx_obj) == 0) {
      mtx_took.store(1);
      mtx_unlock(mtx_obj);
    }
  });
  mtx_thr.join();
  check(mtx_took.load() == 1, "run34 _Mtx_lock usable from another thread");

  auto thrd_id = resolve_fn<u32(TRT_GUEST_ABI*)()>("msvcp140.dll", "_Thrd_id");
  check(thrd_id && thrd_id() == trt_GetCurrentThreadId() && thrd_id() != 0,
        "run34 _Thrd_id matches GetCurrentThreadId and is nonzero");
  std::atomic<u32> other_tid{0};
  std::thread id_thr([&]() {
    if (thrd_id) other_tid.store(thrd_id());
  });
  id_thr.join();
  check(other_tid.load() != 0 && thrd_id && other_tid.load() != thrd_id(),
        "run34 _Thrd_id differs across threads");

  auto thrd_join = resolve_fn<i32(TRT_GUEST_ABI*)(void*)>("msvcp140.dll", "_Thrd_join");
  check(thrd_join && thrd_join(nullptr) != 0, "run34 _Thrd_join null fails honestly");
  using BeginThreadExFn = u64(TRT_GUEST_ABI*)(void*, u32, void*, void*, u32, u32*);
  auto begin_ex = resolve_fn<BeginThreadExFn>("MSVCR100.dll", "_beginthreadex");
  check(begin_ex != nullptr, "run34 _beginthreadex resolves for _Thrd_join");
  // The thread function + ran flag are local to this section (the VC10
  // test's jvm_thread_fn is defined later in this file).
  static std::atomic<int> g_gd34_join_ran{0};
  struct gd34_join_fn {
    static u32 TRT_GUEST_ABI run(void*) {
      g_gd34_join_ran.store(1);
      return 0;
    }
  };
  if (begin_ex && thrd_join) {
    g_gd34_join_ran.store(0);
    u32 tid = 0;
    u64 h = begin_ex(nullptr, 0, (void*)&gd34_join_fn::run, nullptr, 0, &tid);
    check(h != 0 && tid != 0, "run34 _beginthreadex starts a real thread for _Thrd_join");
    if (h) {
      check(thrd_join((void*)h) == 0, "run34 _Thrd_join waits and returns success");
      check(g_gd34_join_ran.load() == 1, "run34 _Thrd_join target thread ran to completion");
      auto close_h = resolve_fn<i32(TRT_STDCALL*)(void*)>("kernel32.dll", "CloseHandle");
      if (close_h) close_h((void*)h);
    }
  }

  auto cnd_init = resolve_fn<void(TRT_GUEST_ABI*)(void*)>("msvcp140.dll", "_Cnd_init_in_situ");
  auto cnd_reg = resolve_fn<void(TRT_GUEST_ABI*)(void*, void*, i32*)>(
      "msvcp140.dll", "_Cnd_register_at_thread_exit");
  auto cnd_broadcast_exit = resolve_fn<void(TRT_GUEST_ABI*)()>(
      "msvcp140.dll", "_Cnd_do_broadcast_at_thread_exit");
  check(cnd_init && cnd_reg && cnd_broadcast_exit,
        "run34 _Cnd_* thread-exit exports resolve");
  if (cnd_init && cnd_reg && cnd_broadcast_exit) {
    alignas(8) u8 cnd_obj[16]{};
    alignas(8) u8 cnd_mtx[16]{};
    i32 cnd_owned = 0;
    cnd_init(cnd_obj);
    cnd_reg(cnd_obj, cnd_mtx, &cnd_owned);
    cnd_broadcast_exit();
    check(cnd_owned == 1, "run34 _Cnd_do_broadcast_at_thread_exit drains the thread-exit queue");
    cnd_broadcast_exit();  // empty queue: no-op, no crash
    check(cnd_owned == 1, "run34 _Cnd_do_broadcast_at_thread_exit empty queue is a no-op");
  }

  // codecvt<char> _Getcat / always_noconv / unshift / id + locale globals (run34 groups 3, 4)
  auto cv_getcat = resolve_fn<u64(TRT_GUEST_ABI*)(void**, const void*)>(
      "msvcp140.dll", "?_Getcat@?$codecvt@DDU_Mbstatet@@@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z");
  auto cv_always_noconv = resolve_fn<u8(TRT_GUEST_ABI*)(const void*)>(
      "msvcp140.dll", "?always_noconv@codecvt_base@std@@QEBA_NXZ");
  auto cv_unshift = resolve_fn<i32(TRT_GUEST_ABI*)(const void*, void*, char*, char*, char**)>(
      "msvcp140.dll", "?unshift@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEAD1AEAPEAD@Z");
  void* char_facet = nullptr;
  check(cv_getcat && cv_getcat(&char_facet, nullptr) == 2 && char_facet != nullptr,
        "run34 codecvt<char>::_Getcat creates the facet (category ctype=2)");
  void* char_facet2 = char_facet;
  check(cv_getcat && cv_getcat(&char_facet2, nullptr) == 2 && char_facet2 == char_facet,
        "run34 codecvt<char>::_Getcat does not recreate an existing facet");
  check(cv_always_noconv && cv_always_noconv(char_facet) == 1,
        "run34 codecvt<char> always_noconv is true (identity)");
  auto cv_wchar_ctor = resolve_fn<void*(TRT_GUEST_ABI*)(void*, u64)>(
      "msvcp120.dll", "??0?$codecvt@_WDH@std@@QEAA@_K@Z");
  alignas(8) u8 wcv[64]{};
  check(cv_wchar_ctor && cv_wchar_ctor(wcv, 0) == wcv,
        "run34 codecvt<wchar> ctor for always_noconv");
  check(cv_always_noconv && cv_always_noconv(wcv) == 0,
        "run34 codecvt<wchar> always_noconv is false");
  char unshift_dst[8]{};
  char* unshift_next = nullptr;
  u64 unshift_state = 0;
  check(cv_unshift && cv_unshift(char_facet, &unshift_state, unshift_dst, unshift_dst + 8,
                                  &unshift_next) == 0 &&
            unshift_next == unshift_dst,
        "run34 codecvt<char>::unshift returns ok with to_next == to");
  void* id_char = resolve_fn<void*>("msvcp140.dll", "?id@?$codecvt@DDU_Mbstatet@@@std@@2V0locale@2@A");
  void* id_wchar = resolve_fn<void*>("msvcp120.dll", "?id@?$codecvt@_WDH@std@@2V0locale@2@A");
  void* id_cnt = resolve_fn<void*>("msvcp140.dll", "?_Id_cnt@id@locale@std@@0HA");
  check(id_char && id_wchar && id_cnt && id_char != id_wchar && id_char != id_cnt,
        "run34 codecvt<char>::id and locale::id::_Id_cnt are distinct DATA exports");
  if (id_char) check(*reinterpret_cast<u64*>(id_char) == 0, "run34 codecvt<char>::id starts unassigned (0)");
  if (id_cnt) check(*reinterpret_cast<i32*>(id_cnt) == 0, "run34 locale::id::_Id_cnt starts at 0");
  auto get_global_loc = resolve_fn<void*(TRT_GUEST_ABI*)()>(
      "msvcp140.dll", "?_Getgloballocale@locale@std@@CAPEAV_Locimp@12@XZ");
  void* gl1 = get_global_loc ? get_global_loc() : nullptr;
  void* gl2 = get_global_loc ? get_global_loc() : nullptr;
  check(gl1 != nullptr && gl1 == gl2, "run34 locale::_Getgloballocale returns a stable _Locimp*");
  if (gl1) {
    u64 gl_vtbl = 0;
    memcpy(&gl_vtbl, gl1, 8);
    i32 gl_refs = 0;
    memcpy(&gl_refs, static_cast<u8*>(gl1) + 8, 4);
    check(gl_vtbl != 0 && gl_refs == 1, "run34 global _Locimp has a real vtable and refs==1");
  }

  // _Xout_of_range + _Throw_Cpp_error throw path (run34 group 5)
  auto xoor = resolve_fn<void(TRT_GUEST_ABI*)(const char*)>(
      "msvcp140.dll", "?_Xout_of_range@std@@YAXPEBD@Z");
  auto throw_cpp = resolve_fn<void(TRT_GUEST_ABI*)(i32)>(
      "msvcp140.dll", "?_Throw_Cpp_error@std@@YAXH@Z");
  std::vector<std::string> gd_logs;
  g_capture_logs = &gd_logs;
  if (xoor) xoor("range_msg");
  if (throw_cpp) throw_cpp(42);
  g_capture_logs = nullptr;
  bool saw_xoor = false, saw_throw_cpp = false, saw_cxx2 = false;
  for (const auto& l : gd_logs) {
    if (l.find("_Xout_of_range(range_msg)") != std::string::npos) saw_xoor = true;
    if (l.find("_Throw_Cpp_error(42)") != std::string::npos) saw_throw_cpp = true;
    if (l.find("_CxxThrowException") != std::string::npos) saw_cxx2 = true;
  }
  check(saw_xoor && saw_throw_cpp && saw_cxx2,
        "run34 _Xout_of_range/_Throw_Cpp_error log and route through _CxxThrowException");

  // __RTDynamicCast (run34 group 11, vcruntime140): MSVC x64 RTTI, COL
  // signature 1 (RVA form). One buffer holds both hierarchies so every
  // RVA is buffer-relative; the COL pointer in each vtable is absolute.
  auto rt_cast = resolve_fn<void*(TRT_GUEST_ABI*)(void*, i32, void*, void*, i32)>(
      "vcruntime140.dll", "__RTDynamicCast");
  if (rt_cast) {
    alignas(8) u8 rtti[512]{};
    auto w64 = [&](size_t off, u64 v) { memcpy(rtti + off, &v, 8); };
    auto w32 = [&](size_t off, u32 v) { memcpy(rtti + off, &v, 4); };
    auto wname = [&](size_t off, const char* s) {
      memcpy(rtti + off + 16, s, strlen(s) + 1);
    };
    // TypeDescriptors: header (16 bytes) + name at +16.
    wname(0, ".?AVBase@@");       // TD_Base at 0 (32 bytes)
    wname(32, ".?AVDerived@@");   // TD_Derived at 32 (32 bytes)
    wname(64, ".?AVUnrelated@@"); // TD_Unrelated at 64 (40 bytes)
    wname(224, ".?AVMulti@@");    // TD_Multi at 224 (32 bytes)
    wname(256, ".?AVBase@@");     // TD_Base copy (same name, different TD) at 256
    // CHD_Derived at 104: {sig=0, attrs=0, num=1, baseArrayRVA=152}
    w32(104, 0);
    w32(108, 0);
    w32(112, 1);
    w32(116, 152);
    // BCD_Base at 120: {pTD RVA=0, numContained=0, mdisp=0, pdisp=-1, vdisp=0, attrs=0, pCHD=0}
    w32(120, 0);
    w32(124, 0);
    w32(128, 0);
    w32(132, 0xFFFFFFFFu);
    w32(136, 0);
    w32(140, 0);
    w32(144, 0);
    // BaseClassArray at 152: [120]
    w32(152, 120);
    // COL_Derived at 160: {sig=1, offset=0, cdOffset=0, pTD=32, pCHD=104, pSelf=160}
    w32(160, 1);
    w32(164, 0);
    w32(168, 0);
    w32(172, 32);
    w32(176, 104);
    w32(180, 160);
    // vtable at 192: [COL ptr (absolute), func]; vfptr = buf+200
    w64(192, (u64)(rtti + 160));
    w64(200, (u64)rt_cast);
    // object at 216: [vfptr]
    w64(216, (u64)(rtti + 200));
    void* obj = rtti + 216;
    void* td_base = rtti + 0;
    void* td_derived = rtti + 32;
    void* td_unrelated = rtti + 64;
    void* td_base_copy = rtti + 256;
    check(rt_cast(obj, 0, td_derived, td_derived, 0) == obj,
          "run34 __RTDynamicCast same-type cast returns the complete object");
    check(rt_cast(obj, 0, td_derived, td_base, 0) == obj,
          "run34 __RTDynamicCast base cast returns the complete object (mdisp 0)");
    check(rt_cast(obj, 0, td_derived, td_base_copy, 0) == obj,
          "run34 __RTDynamicCast matches the target by type name across modules");
    check(rt_cast(obj, 0, td_base, td_derived, 0) == obj,
          "run34 __RTDynamicCast downcast from a base pointer succeeds");
    check(rt_cast(obj, 0, td_derived, td_base, 1) == obj,
          "run34 __RTDynamicCast valid reference cast returns the pointer");
    check(rt_cast(obj, 0, td_derived, td_unrelated, 0) == nullptr,
          "run34 __RTDynamicCast unrelated target returns null");
    check(rt_cast(nullptr, 0, td_derived, td_base, 0) == nullptr,
          "run34 __RTDynamicCast null input returns null");
    check(rt_cast(obj, 0, td_unrelated, td_base, 0) == nullptr,
          "run34 __RTDynamicCast bogus source type returns null");
    check(rt_cast(obj, 0, td_derived, td_unrelated, 1) == nullptr,
          "run34 __RTDynamicCast invalid reference cast returns null (no fake success)");
    // Ambiguous hierarchy: Multi has TWO bases of the same type at mdisp 0 and 8.
    // CHD_Multi at 288: {sig=0, attrs=0, num=2, baseArrayRVA=304}
    w32(288, 0);
    w32(292, 0);
    w32(296, 2);
    w32(300, 304);
    // BaseClassArray at 304: [320, 352]
    w32(304, 320);
    w32(308, 352);
    // BCD_Base1 at 320: {pTD=0, numContained=0, mdisp=0, pdisp=-1, vdisp=0, attrs=0, pCHD=0}
    w32(320, 0);
    w32(324, 0);
    w32(328, 0);
    w32(332, 0xFFFFFFFFu);
    w32(336, 0);
    w32(340, 0);
    w32(344, 0);
    // BCD_Base2 at 352: {pTD=0, numContained=0, mdisp=8, pdisp=-1, vdisp=0, attrs=0, pCHD=0}
    w32(352, 0);
    w32(356, 0);
    w32(360, 8);
    w32(364, 0xFFFFFFFFu);
    w32(368, 0);
    w32(372, 0);
    w32(376, 0);
    // COL_Multi at 384: {sig=1, offset=0, cdOffset=0, pTD=224, pCHD=288, pSelf=384}
    w32(384, 1);
    w32(388, 0);
    w32(392, 0);
    w32(396, 224);
    w32(400, 288);
    w32(404, 384);
    // vtable2 at 416: [COL ptr (absolute), func]; vfptr2 = buf+424
    w64(416, (u64)(rtti + 384));
    w64(424, (u64)rt_cast);
    // object2 at 432: [vfptr2]
    w64(432, (u64)(rtti + 424));
    void* obj2 = rtti + 432;
    void* td_multi = rtti + 224;
    check(rt_cast(obj2, 0, td_multi, td_multi, 0) == obj2,
          "run34 __RTDynamicCast ambiguous hierarchy same-type cast still works");
    check(rt_cast(obj2, 0, td_multi, td_base, 0) == nullptr,
          "run34 __RTDynamicCast ambiguous base cast returns null");
  }

  // basic_iostream bool-init ctors (run34 extra)
  auto iostr_ctor_bool = resolve_fn<void*(TRT_GUEST_ABI*)(void*, void*, u8)>(
      "msvcp140.dll", "??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z");
  auto iostr_ctor_bool2 = resolve_fn<void*(TRT_GUEST_ABI*)(void*, void*, u8, u8)>(
      "msvcp140.dll", "??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N1@Z");
  alignas(8) u8 iostr_b_sb[128]{};
  check(sb_ctor && sb_ctor(iostr_b_sb) == iostr_b_sb, "run34 iostream bool sb ctor");
  alignas(8) u8 iostr_b_mem[160]{};
  check(iostr_ctor_bool && iostr_ctor_bool(iostr_b_mem, iostr_b_sb, 0) == iostr_b_mem,
        "run34 basic_iostream ctor (streambuf*, bool) constructs");
  u64 b_vb1 = 0, b_vb2 = 0;
  memcpy(&b_vb1, iostr_b_mem, 8);
  memcpy(&b_vb2, iostr_b_mem + 16, 8);
  const i32 b_d1 = b_vb1 ? reinterpret_cast<const i32*>(static_cast<uintptr_t>(b_vb1))[1] : -1;
  const i32 b_d2 = b_vb2 ? reinterpret_cast<const i32*>(static_cast<uintptr_t>(b_vb2))[1] : -1;
  check(b_d1 == 32 && b_d2 == 16 && ios_rdbuf(iostr_b_mem + 32) == iostr_b_sb,
        "run34 basic_iostream (bool) vbtable disps 32/16 and rdbuf set");
  alignas(8) u8 iostr_n_mem[160]{};
  check(iostr_ctor_bool2 && iostr_ctor_bool2(iostr_n_mem, iostr_b_sb, 0, 1) == iostr_n_mem,
        "run34 basic_iostream ctor (streambuf*, bool, bool) noinit constructs");
  i32 noinit_fmt = 0;
  i64 noinit_prec = 0;
  memcpy(&noinit_fmt, iostr_n_mem + 32 + 24, 4);
  memcpy(&noinit_prec, iostr_n_mem + 32 + 32, 8);
  check(noinit_fmt == 0 && noinit_prec == 0, "run34 basic_iostream noinit skips basic_ios init");
  if (ios_dtor) {
    ios_dtor(iostr_b_mem + 32);
    ios_dtor(iostr_n_mem + 32);
  }
  if (sb_dtor) sb_dtor(iostr_b_sb);

  // ---- 3. PE32 trap lane (x86_special_msvcp140) ----
  x86_guest_heap_reset();
  x86_context ctx{};
  x86_cpu_init(&ctx);
  check(x86_mem_commit(&ctx, 0x00010000u, 0x40000u) == 0, "msvcp140 PE32 commit guest");
  ctx.seh_sentinel = 0x00010FF0u;
  x86_mem_write8(&ctx, ctx.seh_sentinel, 0xF4u); // HLT
  ctx.regs.esp = 0x0003F000u;
  ctx.regs.eip = 0xF0000020u;
  ctx.regs.fs_base = 0x00030000u;
  x86_mem_write32(&ctx, ctx.regs.fs_base, 0xFFFFFFFFu);
  ctx.running = 1;

  auto x86_thiscall = [&](const char* sym, uint32_t self_va, const uint32_t* a, int n) -> uint32_t {
    int on = 0, oc = 0;
    ctx.regs.ecx = self_va;
    ctx.regs.esp = 0x0003F000u;
    x86_mem_write32(&ctx, ctx.regs.esp, 0x00010500u);
    for (int i = 0; i < n; ++i)
      x86_mem_write32(&ctx, ctx.regs.esp + 4u + static_cast<uint32_t>(i * 4), a[i]);
    return x86_dispatch_import(&ctx, -1, "msvcp140.dll", sym, &on, &oc);
  };

  const uint32_t g_sb = 0x00020000u;
  const uint32_t g_wbuf = 0x00020200u;
  const uint32_t g_rbuf = 0x00020300u;
  const uint32_t g_os = 0x00020400u;
  const uint32_t g_is = 0x00020500u;
  const uint32_t g_iostr = 0x00020600u;
  const uint32_t g_fpos = 0x00020700u;
  const uint32_t g_smanip = 0x00020740u;

  check(x86_thiscall("??0?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAE@XZ", g_sb, nullptr, 0) == g_sb,
        "msvcp140 PE32 sb ctor");
  const uint32_t g_sb_vtbl = x86_mem_read32(&ctx, g_sb);
  const uint32_t g_sb_loc = x86_mem_read32(&ctx, g_sb + 52u);
  check(g_sb_vtbl >= 0x20000000u && g_sb_loc >= 0x20000000u &&
            trt_pe32_is_trap(x86_mem_read32(&ctx, g_sb_vtbl + 4u)),
        "msvcp140 PE32 sb ctor synthesizes guest vtable with trap VAs and guest locale");

  // setp + sputc + sputn (64-bit EDX:EAX return)
  {
    uint32_t a[3] = {g_wbuf, g_wbuf, g_wbuf + 48u};
    x86_thiscall("?setp@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEXPAD00@Z", g_sb, a, 3);
  }
  {
    uint32_t c = 'X';
    check(x86_thiscall("?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHD@Z", g_sb, &c, 1) == 'X',
          "msvcp140 PE32 sputc");
  }
  {
    memcpy(ctx.mem.base + g_wbuf + 32u, "YZ", 3);
    uint32_t a[3] = {g_wbuf + 32u, 2u, 0u};
    uint32_t lo = x86_thiscall("?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAE_JPBD_J@Z", g_sb, a, 3);
    check(lo == 2u && ctx.regs.edx == 0u && memcmp(ctx.mem.base + g_wbuf, "XYZ", 3) == 0,
          "msvcp140 PE32 sputn writes guest buffer and returns EDX:EAX=2");
  }

  // basic_iostream ctor on PE32: verify base2 at +16 and shared basic_ios at +32
  {
    uint32_t a[2] = {g_sb, 1u};
    check(x86_thiscall("??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z",
                       g_iostr, a, 2) == g_iostr,
          "msvcp140 PE32 basic_iostream ctor");
    const uint32_t vb1 = x86_mem_read32(&ctx, g_iostr);
    const uint32_t vb2 = x86_mem_read32(&ctx, g_iostr + 16u);
    check(vb1 && vb2 && x86_mem_read32(&ctx, vb1 + 4u) == 32u &&
              x86_mem_read32(&ctx, vb2 + 4u) == 16u,
          "msvcp140 PE32 basic_iostream vbtable1(+32) & vbtable2(+16) share basic_ios");
  }

  // basic_ostream ctor + write + operator<<(double) + setprecision
  {
    uint32_t a[3] = {g_sb, 0u, 1u};
    x86_thiscall("??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z",
                 g_os, a, 3);
    uint32_t sp_args[3] = {g_smanip, 4u, 0u};
    x86_thiscall("?setprecision@std@@YA?AU?$_Smanip@_J@1@_J@Z", 0u, sp_args, 3);
    const uint32_t pfun_trap = x86_mem_read32(&ctx, g_smanip);
    check(trt_pe32_is_trap(pfun_trap) && x86_mem_read32(&ctx, g_smanip + 8u) == 4u,
          "msvcp140 PE32 setprecision writes trap pfun and 64-bit prec");
    uint32_t ap[3] = {g_os + 8u, 4u, 0u};
    x86_thiscall("__tiramisu_setprecision_apply", 0u, ap, 3);
    check(x86_mem_read32(&ctx, g_os + 8u + 24u) == 4u,
          "msvcp140 PE32 setprecision apply sets ios_base::prec=4");

    uint32_t p_args[3] = {g_wbuf, g_wbuf, g_wbuf + 48u};
    x86_thiscall("?setp@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEXPAD00@Z", g_sb, p_args, 3);
    memset(ctx.mem.base + g_wbuf, 0, 48);
    double dv = 1.5;
    uint64_t dbits = 0;
    memcpy(&dbits, &dv, 8);
    uint32_t da[2] = {static_cast<uint32_t>(dbits), static_cast<uint32_t>(dbits >> 32)};
    x86_thiscall("??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@N@Z", g_os, da, 2);
    check(strcmp(reinterpret_cast<const char*>(ctx.mem.base + g_wbuf), "1.5") == 0,
          "msvcp140 PE32 basic_ostream::operator<<(double) formats 1.5");
  }

  // basic_istream ctor + read + seekg (fails on base streambuf) + tellg
  {
    memcpy(ctx.mem.base + g_rbuf, "pe32data", 8);
    uint32_t ga[3] = {g_rbuf, g_rbuf, g_rbuf + 8u};
    x86_thiscall("?setg@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEXPAD00@Z", g_sb, ga, 3);
    uint32_t ia[3] = {g_sb, 0u, 1u};
    x86_thiscall("??0?$basic_istream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z",
                 g_is, ia, 3);
    const uint32_t g_dst = 0x00020800u;
    uint32_t ra[3] = {g_dst, 4u, 0u};
    x86_thiscall("?read@?$basic_istream@DU?$char_traits@D@std@@@std@@QAEAAV12@PAD_J@Z", g_is, ra, 3);
    check(memcmp(ctx.mem.base + g_dst, "pe32", 4) == 0 &&
              x86_mem_read32(&ctx, g_is + 8u) == 4u,
          "msvcp140 PE32 istream read populates guest buffer and _Chcount at +8");
    x86_thiscall("?tellg@?$basic_istream@DU?$char_traits@D@std@@@std@@QAE?AV?$fpos@U_Mbstatet@@@2@XZ",
                 g_is, &g_fpos, 1);
    check(x86_mem_read32(&ctx, g_fpos) == 0xFFFFFFFFu,
          "msvcp140 PE32 istream tellg on base streambuf yields invalid fpos");
  }

  // PE32 vector-deleting dtor (??_E) must destroy the basic_ios subobject at
  // +24. Poison fmtflags (basic_ios+20) so a wrong-offset dtor frees it.
  {
    x86_mem_write32(&ctx, g_is + 24u + 20u, 0x1234u);
    x86_mem_write32(&ctx, g_is + 24u + 32u, 0xDEADu);
    x86_mem_write32(&ctx, g_is + 24u + 36u, 0xBEEFu);
    uint32_t vd_args[1] = {0u};
    check(x86_thiscall("??_E?$basic_istream@DU?$char_traits@D@std@@@std@@UAEPAXI@Z",
                       g_is, vd_args, 1) == g_is,
          "msvcp140 PE32 ??_E istream flags=0");
    check(x86_mem_read32(&ctx, g_is + 24u + 20u) == 0x1234u &&
              x86_mem_read32(&ctx, g_is + 8u) == 4u,
          "msvcp140 PE32 ??_E istream destroys basic_ios at +24, leaves _Chcount alone");
  }

  // PE32 codecvt in/out
  {
    const uint32_t st_va = 0x00020820u, fn_va = 0x00020830u, tn_va = 0x00020834u;
    uint32_t ca[7] = {st_va, g_rbuf, g_rbuf + 4u, fn_va, g_wbuf, g_wbuf + 4u, tn_va};
    check(x86_thiscall("?in@?$codecvt@DDU_Mbstatet@@@std@@QBEHAAU_Mbstatet@@PBD1AAPBDPAD3AAPAD@Z",
                       0u, ca, 7) == 3u &&
              x86_mem_read32(&ctx, fn_va) == g_rbuf && x86_mem_read32(&ctx, tn_va) == g_wbuf,
          "msvcp140 PE32 codecvt::in");
    check(x86_thiscall("?out@?$codecvt@DDU_Mbstatet@@@std@@QBEHAAU_Mbstatet@@PBD1AAPBDPAD3AAPAD@Z",
                       0u, ca, 7) == 3u &&
              x86_mem_read32(&ctx, fn_va) == g_rbuf && x86_mem_read32(&ctx, tn_va) == g_wbuf,
          "msvcp140 PE32 codecvt::out");
  }

  // PE32 custom streambuf override invoked via guest x86 code
  {
    const uint32_t g_code = 0x00012000u;
    // mov eax, 0x4B ('K'); ret 4
    const uint8_t ov_code[8] = {0xB8, 0x4B, 0x00, 0x00, 0x00, 0xC2, 0x04, 0x00};
    memcpy(ctx.mem.base + g_code, ov_code, sizeof(ov_code));
    const uint32_t g_cvtbl = 0x00020900u;
    memcpy(ctx.mem.base + g_cvtbl, ctx.mem.base + g_sb_vtbl, 15u * 4u);
    x86_mem_write32(&ctx, g_cvtbl + 3u * 4u, g_code); // override slot 3 (overflow)
    x86_mem_write32(&ctx, g_sb, g_cvtbl);
    uint32_t empty_p[3] = {g_wbuf, g_wbuf, g_wbuf};
    x86_thiscall("?setp@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEXPAD00@Z", g_sb, empty_p, 3);
    uint32_t ch = 'Z';
    check(x86_thiscall("?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHD@Z", g_sb, &ch, 1) == 0x4Bu,
          "msvcp140 PE32 sputc dispatches overflow through guest x86 vtable override");
  }

  // PE32 _Xlength_error raises 0xE06D7363 via x86_raise_guest_or_halt
  {
    const uint32_t g_msg = 0x00020980u;
    memcpy(ctx.mem.base + g_msg, "pe32_len", 9);
    ctx.running = 1;
    ctx.execution = X86_EXEC_OK;
    x86_thiscall("?_Xlength_error@std@@YAXPBD@Z", 0u, &g_msg, 1);
    check(ctx.running == 0 && ctx.execution == X86_EXEC_GUEST_ERROR,
          "msvcp140 PE32 _Xlength_error raises unhandled 0xE06D7363 and stops guest");
  }

  x86_guest_heap_reset();
  x86_mem_free(&ctx);
}

// Nebula (run 18): MSVCP140 _Query_perf_counter/_Query_perf_frequency.
// NebulaD11.exe faulted 0xc0000094 at +0x1aac on 0.2.45.0 with the two
// _Query_perf_* calls as the final API events; the synthesizer answered 0
// for the missing frequency and the guest divided by it.
static void test_nebula_query_perf() {
  auto freq = resolve_fn<i64(TRT_GUEST_ABI*)()>("msvcp140.dll", "_Query_perf_frequency");
  auto counter = resolve_fn<i64(TRT_GUEST_ABI*)()>("msvcp140.dll", "_Query_perf_counter");
  check(freq != nullptr, "msvcp140 _Query_perf_frequency resolves");
  check(counter != nullptr, "msvcp140 _Query_perf_counter resolves");
  if (!freq || !counter) return;
  const i64 f = freq();
  check(f == 1000000000ll, "msvcp140 _Query_perf_frequency is 1e9 ns ticks");
  check(f != 0, "msvcp140 _Query_perf_frequency is nonzero (chrono divides by it)");
  const i64 c1 = counter();
  const i64 c2 = counter();
  check(c1 > 0, "msvcp140 _Query_perf_counter is positive");
  check(c2 >= c1, "msvcp140 _Query_perf_counter is monotonic");
  // The STL divide the guest performs: ticks-per-second / frequency must not fault.
  check(f != 0 && (1000000000ll / f) == 1, "msvcp140 chrono frequency divides cleanly");
}

// Nebula (run 20): the last 14 MSVCP140 imports NebulaD11.exe 0.2.45.0 could
// not resolve. The loader answered stubs, the guest called into them and
// faulted 0xc0000005 at whichever missing function it reached first (5 offsets,
// one root cause: the same 48-symbol MSVCP140 gap list). These are the exact
// win64 names from /tmp/wine_msvcp140.spec @ 42c95e676ec8; the two telemetry
// strings that were cut off (64/96-char cap) are the spec forms below.
static void test_run20_msvcp140_imports() {
  static const char* const k_gap_syms[] = {
      "??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@AEAI@Z",
      "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@H@Z",
      "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z",
      "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@_J@Z",
      "?bad@ios_base@std@@QEBA_NXZ",
      "?clog@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A",
      "?gcount@?$basic_istream@DU?$char_traits@D@std@@@std@@QEBA_JXZ",
      "?id@?$ctype@D@std@@2V0locale@2@A",
      "?rdbuf@?$basic_ios@DU?$char_traits@D@std@@@std@@QEAAPEAV?$basic_streambuf@DU?$char_traits@D@std@@@2@PEAV32@@Z",
      "?seekg@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@V?$fpos@U_Mbstatet@@@2@@Z",
      "_Cnd_register_at_thread_exit",
      "_Cnd_unregister_at_thread_exit",
      "?__ExceptionPtrAssign@@YAXPEAXPEBX@Z",
      "?__ExceptionPtrCopyException@@YAXPEAXPEBX1@Z",
  };
  for (const char* s : k_gap_syms) {
    char lbl[192];
    snprintf(lbl, sizeof(lbl), "run20 msvcp140 resolve %s", s);
    check(resolve_fn<void*>("msvcp140.dll", s) != nullptr, lbl);
  }
  check(resolve_fn<void*>(
            "msvcp140.dll",
            "?rdbuf@?$basic_ios@DU?$char_traits@D@std@@@std@@QEAAPEAV?$basic_streambuf@DU?$char_traits@D@std@@@std@@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@std@@@Z") != nullptr,
        "run20 msvcp140 resolve rdbuf-set (msvcp120-era mangling)");

  using SbCtor = void*(TRT_GUEST_ABI*)(void*);
  using SbSetp = void(TRT_GUEST_ABI*)(void*, char*, char*, char*);
  using SbSetg = void(TRT_GUEST_ABI*)(void*, char*, char*, char*);
  using SbSgetc = i32(TRT_GUEST_ABI*)(void*);
  using OsCtor = void*(TRT_GUEST_ABI*)(void*, void*, u8);
  using IsCtor = void*(TRT_GUEST_ABI*)(void*, void*, u8);
  using OsInt = void*(TRT_GUEST_ABI*)(void*, i32);
  using OsInt64 = void*(TRT_GUEST_ABI*)(void*, i64);
  using OsSb = void*(TRT_GUEST_ABI*)(void*, void*);
  using IsUint = void*(TRT_GUEST_ABI*)(void*, u32*);
  using IsRead = void*(TRT_GUEST_ABI*)(void*, char*, i64);
  using IsGcount = i64(TRT_GUEST_ABI*)(void*);
  using IsTellg = void*(TRT_GUEST_ABI*)(void*, void*);
  using IsSeekgPos = void*(TRT_GUEST_ABI*)(void*, const void*);
  using IosSetstate = void(TRT_GUEST_ABI*)(void*, i32, u8);
  using IosClear = void(TRT_GUEST_ABI*)(void*, i32, u8);
  using IosBad = u8(TRT_GUEST_ABI*)(void*);
  using IosRdbuf = void*(TRT_GUEST_ABI*)(void*);
  using IosRdbufSet = void*(TRT_GUEST_ABI*)(void*, void*);
  using CndReg = void(TRT_GUEST_ABI*)(void*, void*, i32*);
  using CndUnreg = void(TRT_GUEST_ABI*)(void*);
  using CndSet = void(TRT_GUEST_ABI*)(void*);
  using EpAssign = void(TRT_GUEST_ABI*)(void*, const void*);
  using EpCopyExc = void(TRT_GUEST_ABI*)(void*, void*, const void*);

  auto sb_ctor = resolve_fn<SbCtor>("msvcp140.dll",
      "??0?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAA@XZ");
  auto sb_setp = resolve_fn<SbSetp>("msvcp140.dll",
      "?setp@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXPEAD00@Z");
  auto sb_setg = resolve_fn<SbSetg>("msvcp140.dll",
      "?setg@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXPEAD00@Z");
  auto sb_sgetc = resolve_fn<SbSgetc>("msvcp140.dll",
      "?sgetc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ");
  auto os_ctor = resolve_fn<OsCtor>("msvcp140.dll",
      "??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z");
  auto is_ctor = resolve_fn<IsCtor>("msvcp140.dll",
      "??0?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z");
  auto os_int = resolve_fn<OsInt>("msvcp140.dll",
      "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@H@Z");
  auto os_int64 = resolve_fn<OsInt64>("msvcp140.dll",
      "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@_J@Z");
  auto os_sb = resolve_fn<OsSb>("msvcp140.dll",
      "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z");
  auto is_uint = resolve_fn<IsUint>("msvcp140.dll",
      "??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@AEAI@Z");
  auto is_read = resolve_fn<IsRead>("msvcp140.dll",
      "?read@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@PEAD_J@Z");
  auto is_gcount = resolve_fn<IsGcount>("msvcp140.dll",
      "?gcount@?$basic_istream@DU?$char_traits@D@std@@@std@@QEBA_JXZ");
  auto is_tellg = resolve_fn<IsTellg>("msvcp140.dll",
      "?tellg@?$basic_istream@DU?$char_traits@D@std@@@std@@QAE?AV?$fpos@U_Mbstatet@@@2@XZ");
  auto is_seekg_pos = resolve_fn<IsSeekgPos>("msvcp140.dll",
      "?seekg@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@V?$fpos@U_Mbstatet@@@2@@Z");
  auto ios_setstate = resolve_fn<IosSetstate>("msvcp140.dll",
      "?setstate@?$basic_ios@DU?$char_traits@D@std@@@std@@QEAAXH_N@Z");
  auto ios_clear = resolve_fn<IosClear>("msvcp140.dll",
      "?clear@?$basic_ios@DU?$char_traits@D@std@@@std@@QEAAXH_N@Z");
  auto ios_bad = resolve_fn<IosBad>("msvcp140.dll", "?bad@ios_base@std@@QEBA_NXZ");
  auto ios_rdbuf = resolve_fn<IosRdbuf>("msvcp140.dll",
      "?rdbuf@?$basic_ios@DU?$char_traits@D@std@@@std@@QEBAPEAV?$basic_streambuf@DU?$char_traits@D@std@@@2@XZ");
  auto ios_rdbuf_set = resolve_fn<IosRdbufSet>("msvcp140.dll",
      "?rdbuf@?$basic_ios@DU?$char_traits@D@std@@@std@@QEAAPEAV?$basic_streambuf@DU?$char_traits@D@std@@@2@PEAV32@@Z");
  auto cnd_init = resolve_fn<CndSet>("msvcp140.dll", "_Cnd_init_in_situ");
  auto cnd_destroy = resolve_fn<CndSet>("msvcp140.dll", "_Cnd_destroy_in_situ");
  auto cnd_reg = resolve_fn<CndReg>("msvcp140.dll", "_Cnd_register_at_thread_exit");
  auto cnd_unreg = resolve_fn<CndUnreg>("msvcp140.dll", "_Cnd_unregister_at_thread_exit");
  auto ep_assign = resolve_fn<EpAssign>("msvcp140.dll",
      "?__ExceptionPtrAssign@@YAXPEAXPEBX@Z");
  auto ep_copyexc = resolve_fn<EpCopyExc>("msvcp140.dll",
      "?__ExceptionPtrCopyException@@YAXPEAXPEBX1@Z");
  if (!sb_ctor || !sb_setp || !sb_setg || !os_ctor || !is_ctor || !os_int ||
      !os_int64 || !os_sb || !is_uint || !is_read || !is_gcount || !is_tellg ||
      !is_seekg_pos || !ios_setstate || !ios_clear || !ios_bad || !ios_rdbuf ||
      !ios_rdbuf_set || !cnd_init || !cnd_destroy || !cnd_reg || !cnd_unreg ||
      !ep_assign || !ep_copyexc) {
    return;
  }

  // ---- basic_ostream::operator<<(int) / operator<<(__int64) ----
  alignas(8) u8 os_mem[128]{};
  alignas(8) u8 sb_mem[128]{};
  char wbuf[128]{};
  sb_ctor(sb_mem);
  sb_setp(sb_mem, wbuf, wbuf, wbuf + sizeof(wbuf));
  check(os_ctor(os_mem, sb_mem, 0) == os_mem, "run20 PE64 ostream ctor");
  u8* bios = os_mem + 16;  // ostream vbtable displacement (Wine ios.c @140)
  i32* fmtfl = reinterpret_cast<i32*>(bios + 24);
  *fmtfl = 0x0200;  // dec
  os_int(os_mem, 0);
  os_int(os_mem, -42);
  os_int(os_mem, 2147483647);
  check(strcmp(wbuf, "0-422147483647") == 0,
        "run20 operator<<(int) formats 0 / -42 / INT_MAX");
  memset(wbuf, 0, sizeof(wbuf));
  sb_setp(sb_mem, wbuf, wbuf, wbuf + sizeof(wbuf));
  *fmtfl = 0x0800 | 0x0008 | 0x0004;  // hex | showbase | uppercase
  os_int(os_mem, 42);
  check(strcmp(wbuf, "0X2A") == 0, "run20 operator<<(int) honors hex/showbase/uppercase");
  memset(wbuf, 0, sizeof(wbuf));
  sb_setp(sb_mem, wbuf, wbuf, wbuf + sizeof(wbuf));
  *fmtfl = 0x0200;
  os_int64(os_mem, -9000000000ll);
  os_int64(os_mem, 1234567890123ll);
  check(strcmp(wbuf, "-90000000001234567890123") == 0,
        "run20 operator<<(__int64) formats the full 64-bit value");

  // ---- basic_ostream::operator<<(basic_streambuf<char>*) ----
  {
    alignas(8) u8 src_sb[128]{};
    char src_buf[8] = "abc";
    sb_ctor(src_sb);
    sb_setg(src_sb, src_buf, src_buf, src_buf + 3);
    memset(wbuf, 0, sizeof(wbuf));
    sb_setp(sb_mem, wbuf, wbuf, wbuf + sizeof(wbuf));
    *fmtfl = 0x0200;
    os_sb(os_mem, src_sb);
    check(strcmp(wbuf, "abc") == 0 && sb_sgetc(src_sb) == -1,
          "run20 operator<<(streambuf*) copies the source until EOF");
    memset(wbuf, 0, sizeof(wbuf));
    sb_setp(sb_mem, wbuf, wbuf, wbuf + sizeof(wbuf));
    os_sb(os_mem, nullptr);
    check(ios_bad(bios) != 0 && wbuf[0] == '\0',
          "run20 operator<<(streambuf*) sets badbit for a null buffer");
    ios_clear(bios, 0, 0);
  }

  // ---- basic_istream::operator>>(unsigned int&) ----
  alignas(8) u8 is_mem[128]{};
  {
    char src[32] = "  42x";
    alignas(8) u8 read_sb[128]{};
    sb_ctor(read_sb);
    sb_setg(read_sb, src, src, src + 5);
    check(is_ctor(is_mem, read_sb, 0) == is_mem, "run20 PE64 istream ctor");
    i32* is_fmtfl = reinterpret_cast<i32*>(is_mem + 24 + 24);
    *is_fmtfl = 0x0201;  // dec | skipws
    u32 out = 0xdeadbeefu;
    is_uint(is_mem, &out);
    check(out == 42u && ios_bad(is_mem + 24) == 0,
          "run20 operator>>(unsigned int) skips whitespace and parses 42");
    char next = 0;
    is_read(is_mem, &next, 1);
    check(next == 'x', "run20 operator>>(unsigned int) leaves the stream at the first non-digit");
  }
  {
    char src[16] = "0x1f";
    alignas(8) u8 read_sb[128]{};
    sb_ctor(read_sb);
    sb_setg(read_sb, src, src, src + 4);
    is_ctor(is_mem, read_sb, 0);
    reinterpret_cast<i32*>(is_mem + 24 + 24)[0] = 0x0001;  // skipws, basefield unset
    u32 out = 0;
    is_uint(is_mem, &out);
    check(out == 31u, "run20 operator>>(unsigned int) accepts a 0x prefix when basefield is unset");
  }
  {
    char src[16] = "ff";
    alignas(8) u8 read_sb[128]{};
    sb_ctor(read_sb);
    sb_setg(read_sb, src, src, src + 2);
    is_ctor(is_mem, read_sb, 0);
    reinterpret_cast<i32*>(is_mem + 24 + 24)[0] = 0x0800;  // hex
    u32 out = 0;
    is_uint(is_mem, &out);
    check(out == 255u, "run20 operator>>(unsigned int) honors the hex basefield");
  }
  {
    char src[16] = "abc";
    alignas(8) u8 read_sb[128]{};
    sb_ctor(read_sb);
    sb_setg(read_sb, src, src, src + 3);
    is_ctor(is_mem, read_sb, 0);
    reinterpret_cast<i32*>(is_mem + 24 + 24)[0] = 0x0201;
    u32 out = 0xfeedfaceu;
    is_uint(is_mem, &out);
    const i32 st = *reinterpret_cast<i32*>(is_mem + 24 + 16);
    check(out == 0xfeedfaceu && (st & 0x02) != 0,
          "run20 operator>>(unsigned int) sets failbit and leaves the target alone");
  }
  {
    char src[24] = "4294967296";
    alignas(8) u8 read_sb[128]{};
    sb_ctor(read_sb);
    sb_setg(read_sb, src, src, src + 10);
    is_ctor(is_mem, read_sb, 0);
    reinterpret_cast<i32*>(is_mem + 24 + 24)[0] = 0x0201;
    u32 out = 0x1234u;
    is_uint(is_mem, &out);
    const i32 st = *reinterpret_cast<i32*>(is_mem + 24 + 16);
    check(out == 0x1234u && (st & 0x02) != 0,
          "run20 operator>>(unsigned int) sets failbit on 32-bit overflow");
  }

  // ---- gcount ----
  {
    char src[16] = "0123456789";
    alignas(8) u8 gc_sb[128]{};
    sb_ctor(gc_sb);
    sb_setg(gc_sb, src, src, src + 10);
    is_ctor(is_mem, gc_sb, 0);
    check(is_gcount(is_mem) == 0, "run20 gcount is 0 on a fresh istream");
    char dst[4]{};
    is_read(is_mem, dst, 4);
    check(is_gcount(is_mem) == 4 && memcmp(dst, "0123", 4) == 0,
          "run20 gcount reports the last read() count");
  }

  // ---- basic_ios::rdbuf(streambuf*) ----
  {
    alignas(8) u8 other_sb[128]{};
    sb_ctor(other_sb);
    ios_setstate(bios, 0x04, 0);  // badbit
    check(ios_bad(bios) != 0, "run20 ios_base::bad reports badbit");
    void* old = ios_rdbuf_set(bios, other_sb);
    check(old == sb_mem && ios_rdbuf(bios) == other_sb && ios_bad(bios) == 0,
          "run20 rdbuf(streambuf*) returns the old buffer, stores the new one, clears state");
    check(ios_rdbuf_set(bios, sb_mem) == other_sb,
          "run20 rdbuf(streambuf*) round-trips the previous buffer");
    ios_clear(bios, 0, 0);
  }

  // ---- basic_istream::seekg(fpos) ----
  {
    struct run20_fpos { i64 off; i64 pos; i32 wchar_; u16 byte; u16 state; };
    static i64 g_pos = -1;
    static i64 g_seen = -1;
    struct custom_seekpos {
      static void* TRT_GUEST_ABI seekpos(void*, void* ret, const void* in, i32) {
        const auto* f = static_cast<const run20_fpos*>(in);
        g_seen = f ? f->off : -2;
        g_pos = g_seen;
        auto* out = static_cast<run20_fpos*>(ret);
        if (out) {
          out->off = g_pos;
          out->pos = g_pos;
          out->wchar_ = 0;
          out->byte = 0;
          out->state = 0;
        }
        return ret;
      }
    };
    // tellg() observes the position through seekoff (vtable slot 10), not
    // seekpos (slot 11): without a custom seekoff it returns the base
    // streambuf's invalid fpos (-1) even after a successful seekg.
    struct custom_seekoff {
      static void* TRT_GUEST_ABI seekoff(void*, void* ret, i64 off, i32 way, i32) {
        i64 pos = (way == 0) ? off : (way == 2) ? 10 + off : g_pos + off;
        g_pos = pos;
        auto* out = static_cast<run20_fpos*>(ret);
        if (out) {
          out->off = pos;
          out->pos = pos;
          out->wchar_ = 0;
          out->byte = 0;
          out->state = 0;
        }
        return ret;
      }
    };
    static void* g_sb_vt[15]{};
    alignas(8) u8 sk_sb[128]{};
    sb_ctor(sk_sb);
    void* vptr = nullptr;
    memcpy(&vptr, sk_sb, 8);
    for (int i = 0; i < 15; ++i)
      g_sb_vt[i] = reinterpret_cast<void**>(vptr)[i];
    g_sb_vt[11] = reinterpret_cast<void*>(&custom_seekpos::seekpos);
    g_sb_vt[10] = reinterpret_cast<void*>(&custom_seekoff::seekoff);
    void* custom_vt = g_sb_vt;
    memcpy(sk_sb, &custom_vt, 8);
    char sk_src[16] = "0123456789";
    sb_setg(sk_sb, sk_src, sk_src, sk_src + 10);
    is_ctor(is_mem, sk_sb, 0);
    run20_fpos want{7, 7, 0, 0, 0};
    is_seekg_pos(is_mem, &want);
    run20_fpos got{};
    is_tellg(is_mem, &got);
    check(g_seen == 7 && got.off == 7,
          "run20 seekg(fpos) forwards to seekpos and moves the get position");
  }

  // ---- _Cnd_register/unregister_at_thread_exit ----
  {
    alignas(8) u8 cnd_mem[64]{};
    cnd_init(cnd_mem);
    const u64 mtx_key = 0x00007f20c0deull;
    i32 owned = 0;
    trt_msvcp140_pe64_mtx_lock(mtx_key);
    cnd_reg(cnd_mem, reinterpret_cast<void*>(uintptr_t(mtx_key)), &owned);
    trt_msvcp140_cnd_thread_exit();
    check(owned == 1, "run20 _Cnd_register_at_thread_exit releases and flags at thread exit");
    trt_msvcp140_pe64_mtx_lock(mtx_key);
    trt_msvcp140_pe64_mtx_unlock(mtx_key);
    owned = 0;
    trt_msvcp140_pe64_mtx_lock(mtx_key);
    cnd_reg(cnd_mem, reinterpret_cast<void*>(uintptr_t(mtx_key)), &owned);
    cnd_unreg(reinterpret_cast<void*>(uintptr_t(mtx_key)));
    trt_msvcp140_cnd_thread_exit();
    check(owned == 0, "run20 _Cnd_unregister_at_thread_exit drops the queued release");
    trt_msvcp140_pe64_mtx_unlock(mtx_key);
    trt_msvcp140_pe64_mtx_destroy(mtx_key);
    cnd_destroy(cnd_mem);
  }

  // ---- std::exception_ptr assign / copy ----
  {
    struct ep_t { void* rec; void* ref; };
    void* rec1 = malloc(152);
    void* rec2 = malloc(152);
    i32* ref1 = static_cast<i32*>(malloc(sizeof(i32)));
    i32* ref2 = static_cast<i32*>(malloc(sizeof(i32)));
    if (!rec1 || !rec2 || !ref1 || !ref2) {
      free(rec1); free(rec2); free(ref1); free(ref2);
      check(false, "run20 exception_ptr test allocation");
    } else {
      memset(rec1, 0, 152);
      memset(rec2, 0, 152);
      *ref1 = 1;
      *ref2 = 1;
      ep_t src{rec1, ref1}, dst{rec2, ref2}, empty{nullptr, nullptr}, fresh{nullptr, nullptr};
      ep_assign(&dst, &src);
      check(dst.rec == rec1 && dst.ref == ref1 && *ref1 == 2,
            "run20 __ExceptionPtrAssign shares the record and bumps the refcount");
      ep_assign(&dst, &empty);
      check(dst.rec == nullptr && dst.ref == nullptr && *ref1 == 1,
            "run20 __ExceptionPtrAssign from an empty ptr drops one reference");
      ep_assign(&fresh, &src);
      check(fresh.rec == rec1 && *ref1 == 2,
            "run20 __ExceptionPtrAssign populates an empty exception_ptr");
      ep_assign(&src, &src);
      check(src.rec == rec1 && src.ref == ref1 && *ref1 == 2,
            "run20 __ExceptionPtrAssign to self is a no-op");
      ep_assign(&fresh, &empty);
      ep_assign(&src, &empty);  // last reference: frees rec1/ref1 (dst freed rec2/ref2)
      check(src.rec == nullptr && src.ref == nullptr,
            "run20 __ExceptionPtrAssign releasing the last reference empties the ptr");
    }
    // A real exception_ptr is empty {0,0} or holds a valid record: {1,1}
    // is not a state __ExceptionPtrCopyException must tolerate (Wine
    // destroys the old value first, same as here).
    ep_t ce{nullptr, nullptr};
    ep_copyexc(&ce, nullptr, nullptr);
    check(ce.rec == nullptr && ce.ref == nullptr,
          "run20 __ExceptionPtrCopyException without an exception type stays empty");
  }

  // ---- DATA exports: clog and ctype<char>::id ----
  {
    auto clog = resolve_fn<u8*>("msvcp140.dll",
        "?clog@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A");
    auto cerr_obj = resolve_fn<u8*>("msvcp120.dll",
        "?cerr@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A");
    auto cout_obj = resolve_fn<u8*>("msvcp120.dll",
        "?cout@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A");
    auto ctype_id = resolve_fn<u64*>("msvcp140.dll", "?id@?$ctype@D@std@@2V0locale@2@A");
    auto codecvt_id = resolve_fn<u64*>("msvcp120.dll", "?id@?$codecvt@_WDH@std@@2V0locale@2@A");
    check(clog != nullptr && reinterpret_cast<uintptr_t>(clog) % 8 == 0,
          "run20 std::clog DATA export is an aligned live object");
    if (clog) {
      void* sb = ios_rdbuf(clog + 16);
      u64 tie = 0;
      memcpy(&tie, clog + 16 + 80, 8);
      check(sb != nullptr && sb != ios_rdbuf(cerr_obj ? cerr_obj + 16 : nullptr),
            "run20 std::clog owns its own stderr streambuf (not cerr's)");
      check(cout_obj && tie == reinterpret_cast<u64>(cout_obj),
            "run20 std::clog is tied to std::cout");
    }
    check(ctype_id != nullptr && ctype_id != codecvt_id && *ctype_id == 0,
          "run20 ctype<char>::id is a distinct zero-initialized locale::id");
  }
}

// Nebula (run 20, Concurrency Runtime group): the last 15 of the 48 MSVCP140
// imports NebulaD11.exe 0.2.45.0 could not resolve. Resolving them is not the
// whole fix - the guest calls them, so the chore queue has to actually run a
// chore on a pool thread and _CallInContext has to actually invoke the stored
// std::function<void()> and destroy the by-value temporary.
static std::atomic<int> g_concrt_chore_runs{0};
static void* g_concrt_chore_arg = nullptr;
static u32 g_concrt_chore_tid = 0;
static void TRT_GUEST_ABI concrt_test_chore(void* arg) {
  g_concrt_chore_arg = arg;
  g_concrt_chore_tid = trt_GetCurrentThreadId();
  g_concrt_chore_runs.fetch_add(1);
}
static int g_concrt_fn_calls = 0;
static int g_concrt_delete_flags = -1;
static void* g_concrt_delete_impl = nullptr;
static void TRT_GUEST_ABI concrt_test_do_call(void* impl) {
  (void)impl;
  ++g_concrt_fn_calls;
}
static void TRT_GUEST_ABI concrt_test_delete_this(void* impl, u32 dealloc) {
  g_concrt_delete_impl = impl;
  g_concrt_delete_flags = (int)dealloc;
}

static void test_run20_concrt_details() {
  static const char* const k_concrt_syms[] = {
      "??0task_continuation_context@Concurrency@@AEAA@XZ",
      "?GetCurrentThreadId@platform@details@Concurrency@@YAJXZ",
      "?ReportUnhandledError@_ExceptionHolder@details@Concurrency@@AEAAXXZ",
      "?_CallInContext@_ContextCallback@details@Concurrency@@QEBAXV?$function@$$A6AXXZ@std@@_N@Z",
      "?_Capture@_ContextCallback@details@Concurrency@@AEAAXXZ",
      "?_Reset@_ContextCallback@details@Concurrency@@AEAAXXZ",
      "?_LogCancelTask@_TaskEventLogger@details@Concurrency@@QEAAXXZ",
      "?_LogScheduleTask@_TaskEventLogger@details@Concurrency@@QEAAX_N@Z",
      "?_LogTaskCompleted@_TaskEventLogger@details@Concurrency@@QEAAXXZ",
      "?_LogTaskExecutionCompleted@_TaskEventLogger@details@Concurrency@@QEAAXXZ",
      "?_LogWorkItemCompleted@_TaskEventLogger@details@Concurrency@@QEAAXXZ",
      "?_LogWorkItemStarted@_TaskEventLogger@details@Concurrency@@QEAAXXZ",
      "?_Release_chore@details@Concurrency@@YAXPEAU_Threadpool_chore@12@@Z",
      "?_ReportUnobservedException@details@Concurrency@@YAXXZ",
      "?_Schedule_chore@details@Concurrency@@YAHPEAU_Threadpool_chore@12@@Z",
  };
  for (const char* s : k_concrt_syms) {
    char lbl[192];
    snprintf(lbl, sizeof(lbl), "run20 concrt resolve %s", s);
    check(resolve_fn<void*>("msvcp140.dll", s) != nullptr, lbl);
  }

  auto get_tid = resolve_fn<u32(TRT_GUEST_ABI*)()>("kernel32.dll", "GetCurrentThreadId");
  auto cc_tid = resolve_fn<u32(TRT_GUEST_ABI*)()>(
      "msvcp140.dll", "?GetCurrentThreadId@platform@details@Concurrency@@YAJXZ");
  auto tc_ctor = resolve_fn<void*(TRT_GUEST_ABI*)(void*)>(
      "msvcp140.dll", "??0task_continuation_context@Concurrency@@AEAA@XZ");
  auto ctx_capture = resolve_fn<void(TRT_GUEST_ABI*)(void*)>(
      "msvcp140.dll", "?_Capture@_ContextCallback@details@Concurrency@@AEAAXXZ");
  auto ctx_reset = resolve_fn<void(TRT_GUEST_ABI*)(void*)>(
      "msvcp140.dll", "?_Reset@_ContextCallback@details@Concurrency@@AEAAXXZ");
  auto ctx_call = resolve_fn<void(TRT_GUEST_ABI*)(void*, void*, u8)>(
      "msvcp140.dll",
      "?_CallInContext@_ContextCallback@details@Concurrency@@QEBAXV?$function@$$A6AXXZ@std@@_N@Z");
  auto sched = resolve_fn<i32(TRT_GUEST_ABI*)(void*)>(
      "msvcp140.dll", "?_Schedule_chore@details@Concurrency@@YAHPEAU_Threadpool_chore@12@@Z");
  auto release = resolve_fn<void(TRT_GUEST_ABI*)(void*)>(
      "msvcp140.dll", "?_Release_chore@details@Concurrency@@YAXPEAU_Threadpool_chore@12@@Z");
  if (!get_tid || !cc_tid || !tc_ctor || !ctx_capture || !ctx_reset || !ctx_call ||
      !sched || !release) {
    return;
  }

  // ??0task_continuation_context: an empty (all-zero) continuation context.
  alignas(8) u8 tcc[16];
  memset(tcc, 0xAA, sizeof(tcc));
  tc_ctor(tcc);
  bool zeroed = true;
  for (size_t i = 0; i < sizeof(tcc); ++i) {
    if (tcc[i]) zeroed = false;
  }
  check(zeroed, "run20 task_continuation_context ctor zeroes the empty context");

  // ?GetCurrentThreadId@platform: the tid kernel32 reports to the guest.
  check(cc_tid() == get_tid(),
        "run20 Concurrency::GetCurrentThreadId matches kernel32 GetCurrentThreadId");

  // _Capture/_Reset record host-side capture state; the guest object's bytes are
  // concrt-private, so the bridge must not write into them.
  alignas(8) u8 ctx_cb[16];
  memset(ctx_cb, 0x5A, sizeof(ctx_cb));
  ctx_capture(ctx_cb);
  ctx_reset(ctx_cb);
  bool untouched = true;
  for (size_t i = 0; i < sizeof(ctx_cb); ++i) {
    if (ctx_cb[i] != 0x5A) untouched = false;
  }
  check(untouched, "run20 _Capture/_Reset leave the guest _ContextCallback bytes alone");

  // _CallInContext: invoke the stored std::function<void()> and destroy the
  // by-value temporary via _Delete_this(bool). An in-situ impl ("_Impl points at
  // the function's own storage") must be destroyed, not deallocated.
  {
    alignas(16) u8 func[64];
    memset(func, 0, sizeof(func));
    void* vtable[6] = {nullptr, nullptr,
                       reinterpret_cast<void*>(&concrt_test_do_call), nullptr,
                       reinterpret_cast<void*>(&concrt_test_delete_this), nullptr};
    void** impl = reinterpret_cast<void**>(func);
    impl[0] = vtable;
    memcpy(func + 56, &impl, sizeof(impl));
    g_concrt_fn_calls = 0;
    g_concrt_delete_flags = -1;
    g_concrt_delete_impl = nullptr;
    ctx_call(ctx_cb, func, 0);
    check(g_concrt_fn_calls == 1, "run20 _CallInContext invokes the stored callable");
    check(g_concrt_delete_impl == reinterpret_cast<void*>(func) &&
              g_concrt_delete_flags == 0,
          "run20 _CallInContext destroys an in-situ std::function without deallocating");
  }
  {
    // Real small callables have _Impl at func+offset (small-object buffer),
    // not func itself: still in-situ, still no deallocation.
    alignas(16) u8 func[64];
    memset(func, 0, sizeof(func));
    void* vtable[6] = {nullptr, nullptr,
                       reinterpret_cast<void*>(&concrt_test_do_call), nullptr,
                       reinterpret_cast<void*>(&concrt_test_delete_this), nullptr};
    void** impl = reinterpret_cast<void**>(func + 8);
    impl[0] = vtable;
    memcpy(func + 56, &impl, sizeof(impl));
    g_concrt_fn_calls = 0;
    g_concrt_delete_flags = -1;
    g_concrt_delete_impl = nullptr;
    ctx_call(ctx_cb, func, 0);
    check(g_concrt_fn_calls == 1 &&
              g_concrt_delete_impl == reinterpret_cast<void*>(func + 8) &&
              g_concrt_delete_flags == 0,
          "run20 _CallInContext destroys a func+8 in-situ std::function without deallocating");
  }
  {
    alignas(16) u8 empty_fn[64] = {0};
    g_concrt_fn_calls = 0;
    ctx_call(ctx_cb, empty_fn, 0);
    check(g_concrt_fn_calls == 0,
          "run20 _CallInContext with an empty std::function calls nothing");
  }

  // _Schedule_chore / _Release_chore: the chore callback must really run, on a
  // pool thread, with the chore's argument.
  {
    void* chore[3] = {nullptr, reinterpret_cast<void*>(&concrt_test_chore),
                      reinterpret_cast<void*>(static_cast<uintptr_t>(0x1150))};
    g_concrt_chore_runs.store(0);
    g_concrt_chore_arg = nullptr;
    g_concrt_chore_tid = 0;
    const u32 caller_tid = get_tid();
    check(sched(chore) == 0, "run20 _Schedule_chore reports success");
    check(chore[0] != nullptr, "run20 _Schedule_chore stores a work handle");
    for (int i = 0; i < 3000 && g_concrt_chore_runs.load() == 0; ++i) usleep(1000);
    check(g_concrt_chore_runs.load() == 1 &&
              g_concrt_chore_arg == reinterpret_cast<void*>(static_cast<uintptr_t>(0x1150)),
          "run20 _Schedule_chore actually runs the chore with its argument");
    check(g_concrt_chore_tid != 0 && g_concrt_chore_tid != caller_tid,
          "run20 chore callback runs on a pool thread, not the caller");
    release(chore);
    check(chore[0] == nullptr, "run20 _Release_chore clears the work handle");
    release(chore);
    check(chore[0] == nullptr, "run20 _Release_chore is idempotent on a released chore");
  }

  // The six _TaskEventLogger sinks record nothing (ETW-only in MSVC) and the two
  // exception reports surface instead of swallowing: no crash, and the reports
  // do reach the log.
  auto log_cancel = resolve_fn<void(TRT_GUEST_ABI*)(void*)>(
      "msvcp140.dll", "?_LogCancelTask@_TaskEventLogger@details@Concurrency@@QEAAXXZ");
  auto log_schedule = resolve_fn<void(TRT_GUEST_ABI*)(void*, u8)>(
      "msvcp140.dll", "?_LogScheduleTask@_TaskEventLogger@details@Concurrency@@QEAAX_N@Z");
  auto report_unhandled = resolve_fn<void(TRT_GUEST_ABI*)(void*)>(
      "msvcp140.dll", "?ReportUnhandledError@_ExceptionHolder@details@Concurrency@@AEAAXXZ");
  auto report_unobserved = resolve_fn<void(TRT_GUEST_ABI*)()>(
      "msvcp140.dll", "?_ReportUnobservedException@details@Concurrency@@YAXXZ");
  std::vector<std::string> logs;
  g_capture_logs = &logs;
  if (log_cancel) log_cancel(ctx_cb);
  if (log_schedule) log_schedule(ctx_cb, 1);
  if (report_unhandled) report_unhandled(ctx_cb);
  if (report_unobserved) report_unobserved();
  g_capture_logs = nullptr;
  bool saw_holder = false, saw_unobserved = false;
  for (const auto& l : logs) {
    if (l.find("unhandled exception in a PPL task") != std::string::npos) saw_holder = true;
    if (l.find("_ReportUnobservedException") != std::string::npos) saw_unobserved = true;
  }
  check(saw_holder, "run20 _ExceptionHolder::ReportUnhandledError surfaces the exception");
  check(saw_unobserved, "run20 _ReportUnobservedException surfaces the unobserved task");
}

static void init_minimal_pe32(std::vector<u8>& buf, u32 size_of_image);

// Wine-port module 3 regression: msvcp120 iostream/locale/codecvt<wchar>/DATA
// exports (PE64 bridge table + PE32 trap lane + PE32 DATA IAT patching).
static void test_wineport_msvcp120() {
  // ---- 1. PE64 resolution across all 43 telemetry symbols (x86 + PE64 forms) ----
  static const char* const k_syms_120[] = {
      "??0?$basic_ios@DU?$char_traits@D@std@@@std@@IAE@XZ",
      "??0?$basic_ios@DU?$char_traits@D@std@@@std@@IEAA@XZ",
      "??0?$codecvt@_WDH@std@@QAE@I@Z",
      "??0?$codecvt@_WDH@std@@QEAA@_K@Z",
      "??4?$_Yarn@D@std@@QAEAAV01@PBD@Z",
      "??4?$_Yarn@D@std@@QEAAAEAV01@PEBD@Z",
      "??5?$basic_istream@DU?$char_traits@D@std@@@std@@QAEAAV01@AAM@Z",
      "??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@AEAM@Z",
      "??5?$basic_istream@DU?$char_traits@D@std@@@std@@QAEAAV01@AAN@Z",
      "??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@AEAN@Z",
      "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@G@Z",
      "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@G@Z",
      "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@I@Z",
      "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@I@Z",
      "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@P6AAAV01@AAV01@@Z@Z",
      "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@P6AAEAV01@AEAV01@@Z@Z",
      "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@_N@Z",
      "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@_N@Z",
      "??_7?$codecvt@_WDH@std@@6B@",
      "??_7codecvt_base@std@@6B@",
      "??_D?$basic_istream@DU?$char_traits@D@std@@@std@@QAEXXZ",
      "??_D?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAXXZ",
      "?_Getcat@?$codecvt@_WDH@std@@SAIPAPBVfacet@locale@2@PBV42@@Z",
      "?_Getcat@?$codecvt@_WDH@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z",
      "?_Ipfx@?$basic_istream@DU?$char_traits@D@std@@@std@@QAE_N_N@Z",
      "?_Ipfx@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA_N_N@Z",
      "?_Locimp_Addfac@_Locimp@locale@std@@CAXPAV123@PAVfacet@23@I@Z",
      "?_Locimp_Addfac@_Locimp@locale@std@@CAXPEAV123@PEAVfacet@23@_K@Z",
      "?_New_Locimp@_Locimp@locale@std@@CAPAV123@ABV123@@Z",
      "?_New_Locimp@_Locimp@locale@std@@CAPEAV123@AEBV123@@Z",
      "?_Osfx@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEXXZ",
      "?_Osfx@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAXXZ",
      "?cerr@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A",
      "?cout@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A",
      "?flush@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV12@XZ",
      "?flush@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@XZ",
      "?get@?$basic_istream@DU?$char_traits@D@std@@@std@@QAEHXZ",
      "?get@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAHXZ",
      "?id@?$codecvt@_WDH@std@@2V0locale@2@A",
      "?in@?$codecvt@_WDH@std@@QBEHAAHPBD1AAPBDPA_W3AAPA_W@Z",
      "?in@?$codecvt@_WDH@std@@QEBAHAEAHPEBD1AEAPEBDPEA_W3AEAPEA_W@Z",
      "?out@?$codecvt@_WDH@std@@QBEHAAHPB_W1AAPB_WPAD3AAPAD@Z",
      "?out@?$codecvt@_WDH@std@@QEBAHAEAHPEB_W1AEAPEB_WPEAD3AEAPEAD@Z",
      "?overflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHH@Z",
      "?overflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAHH@Z",
      "?pbackfail@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHH@Z",
      "?pbackfail@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAHH@Z",
      "?put@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV12@D@Z",
      "?put@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@D@Z",
      "?sbumpc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHXZ",
      "?sbumpc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ",
      "?seekoff@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE?AV?$fpos@H@2@_JHH@Z",
      "?seekoff@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA?AV?$fpos@H@2@_JHH@Z",
      "?seekpos@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE?AV?$fpos@H@2@V32@H@Z",
      "?seekpos@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA?AV?$fpos@H@2@V32@H@Z",
      "?sgetc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHXZ",
      "?sgetc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ",
      "?sgetn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAE_JPAD_J@Z",
      "?sgetn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAA_JPEAD_J@Z",
      "?snextc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHXZ",
      "?snextc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ",
      "?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHD@Z",
      "?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHD@Z",
      "?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAE_JPBD_J@Z",
      "?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAA_JPEBD_J@Z",
      "?tellp@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAE?AV?$fpos@H@2@XZ",
      "?tellp@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAA?AV?$fpos@H@2@XZ",
      "?uncaught_exception@std@@YA_NXZ",
      "?underflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHXZ",
      "?underflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAHXZ",
      "?widen@?$basic_ios@DU?$char_traits@D@std@@@std@@QBEDD@Z",
      "?widen@?$basic_ios@DU?$char_traits@D@std@@@std@@QEBADD@Z",
      "_FInf",
      "_FNan",
      "_Inf",
      "_Nan",
  };
  for (const char* s : k_syms_120) {
    char lbl[160];
    snprintf(lbl, sizeof(lbl), "msvcp120 resolve %s", s);
    check(resolve_fn<void*>("msvcp120.dll", s) != nullptr, lbl);
  }

  // ---- 2. PE64 behavior: IEEE constants, cout/cerr, _Yarn, _Locimp, codecvt<wchar>, streams ----
  auto p_finf = resolve_fn<const u32*>("msvcp120.dll", "_FInf");
  auto p_fnan = resolve_fn<const u32*>("msvcp120.dll", "_FNan");
  auto p_inf = resolve_fn<const u64*>("msvcp120.dll", "_Inf");
  auto p_nan = resolve_fn<const u64*>("msvcp120.dll", "_Nan");
  check(p_finf && *p_finf == 0x7f800000u &&
            p_fnan && *p_fnan == 0x7fc00000u &&
            p_inf && *p_inf == 0x7ff0000000000000ULL &&
            p_nan && *p_nan == 0x7ff8000000000000ULL,
        "msvcp120 PE64 _FInf/_FNan/_Inf/_Nan IEEE-754 bit patterns");

  auto p_cout = resolve_fn<u8*>("msvcp120.dll", "?cout@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A");
  auto p_cerr = resolve_fn<u8*>("msvcp120.dll", "?cerr@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A");
  auto p_id = resolve_fn<u64*>("msvcp120.dll", "?id@?$codecvt@_WDH@std@@2V0locale@2@A");
  auto p_cv_vt = resolve_fn<void**>("msvcp120.dll", "??_7?$codecvt@_WDH@std@@6B@");
  auto p_cvb_vt = resolve_fn<void**>("msvcp120.dll", "??_7codecvt_base@std@@6B@");
  auto os_flush120 = resolve_fn<void*(TRT_GUEST_ABI*)(void*)>(
      "msvcp120.dll", "?flush@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@XZ");
  auto os_tellp120 = resolve_fn<void*(TRT_GUEST_ABI*)(void*, void*)>(
      "msvcp120.dll", "?tellp@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAA?AV?$fpos@H@2@XZ");
  struct test_fpos_int { i64 off; i64 pos; i32 state; u32 pad; };
  static_assert(sizeof(test_fpos_int) == 24, "fpos<int> must be 24 bytes");
  static_assert(offsetof(test_fpos_int, off) == 0 &&
                offsetof(test_fpos_int, pos) == 8 &&
                offsetof(test_fpos_int, state) == 16,
                "fpos<int> layout mismatch");

  if (p_cout && p_cerr && os_flush120 && os_tellp120) {
    u64 cout_sb = 0, cerr_tie = 0;
    i32 cerr_fmt = 0;
    memcpy(&cout_sb, p_cout + 16 + 72, 8);
    memcpy(&cerr_tie, p_cerr + 16 + 80, 8);
    memcpy(&cerr_fmt, p_cerr + 16 + 24, 4);
    test_fpos_int fp{};
    fp.state = 99;
    os_tellp120(p_cout, &fp);
    check(cout_sb != 0 && cerr_tie == reinterpret_cast<uintptr_t>(p_cout) &&
              (cerr_fmt & 0x0002) != 0 && os_flush120(p_cout) == p_cout &&
              fp.off == -1 && fp.pos == 0 && fp.state == 0 &&
              p_id != nullptr && p_cv_vt != nullptr && p_cvb_vt != nullptr,
          "msvcp120 PE64 cout/cerr initialized, tied, flushable, tellp returns invalid fpos<int>");
  } else {
    check(false, "msvcp120 PE64 cout/cerr DATA exports resolve");
  }

  auto uncaught = resolve_fn<u8(TRT_GUEST_ABI*)()>("msvcp120.dll", "?uncaught_exception@std@@YA_NXZ");
  check(uncaught && uncaught() == 0, "msvcp120 PE64 uncaught_exception returns 0");

  // _Yarn<char>::operator=
  auto yarn_assign = resolve_fn<void*(TRT_GUEST_ABI*)(void*, const char*)>(
      "msvcp120.dll", "??4?$_Yarn@D@std@@QEAAAEAV01@PEBD@Z");
  struct test_yarn64 { char* str; char null_ch; char pad[7]; } y64{};
  check(yarn_assign && yarn_assign(&y64, "en_US.UTF-8") == &y64 &&
            y64.str != nullptr && strcmp(y64.str, "en_US.UTF-8") == 0,
        "msvcp120 PE64 _Yarn::operator= duplicates string");
  if (yarn_assign) {
    check(yarn_assign(&y64, "C") == &y64 && y64.str != nullptr && strcmp(y64.str, "C") == 0,
          "msvcp120 PE64 _Yarn::operator= replaces existing string");
    check(yarn_assign(&y64, nullptr) == &y64 && y64.str == nullptr,
          "msvcp120 PE64 _Yarn::operator=(nullptr) clears pointer");
  }

  // _Locimp + codecvt<wchar_t, char, int> on PE64
  auto new_locimp = resolve_fn<u8*(TRT_GUEST_ABI*)(const void*)>(
      "msvcp120.dll", "?_New_Locimp@_Locimp@locale@std@@CAPEAV123@AEBV123@@Z");
  auto addfac = resolve_fn<void(TRT_GUEST_ABI*)(void*, void*, u64)>(
      "msvcp120.dll", "?_Locimp_Addfac@_Locimp@locale@std@@CAXPEAV123@PEAVfacet@23@_K@Z");
  auto cv_getcat = resolve_fn<u64(TRT_GUEST_ABI*)(void**, const void*)>(
      "msvcp120.dll", "?_Getcat@?$codecvt@_WDH@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z");
  auto cv_in120 = resolve_fn<i32(TRT_GUEST_ABI*)(const void*, void*, const char*, const char*, const char**, u16*, u16*, u16**)>(
      "msvcp120.dll", "?in@?$codecvt@_WDH@std@@QEBAHAEAHPEBD1AEAPEBDPEA_W3AEAPEA_W@Z");
  auto cv_out120 = resolve_fn<i32(TRT_GUEST_ABI*)(const void*, void*, const u16*, const u16*, const u16**, char*, char*, char**)>(
      "msvcp120.dll", "?out@?$codecvt@_WDH@std@@QEBAHAEAHPEB_W1AEAPEB_WPEAD3AEAPEAD@Z");
  auto cv_ctor120 = resolve_fn<void*(TRT_GUEST_ABI*)(void*, u64)>(
      "msvcp120.dll", "??0?$codecvt@_WDH@std@@QEAA@_K@Z");

  u8* locimp64 = new_locimp ? new_locimp(nullptr) : nullptr;
  check(locimp64 != nullptr, "msvcp120 PE64 _New_Locimp allocates _Locimp");
  if (locimp64 && yarn_assign && cv_getcat && addfac && cv_in120 && cv_out120) {
    yarn_assign(locimp64 + 40, "en_US.UTF-8");
    struct test_locale120_64 { void* ptr; } loc64{locimp64};
    void* pfacet = nullptr;
    check(cv_getcat(&pfacet, &loc64) == 2 && pfacet != nullptr,
          "msvcp120 PE64 codecvt::_Getcat constructs UTF-8 codecvt facet from 120 locale");
    if (pfacet) {
      addfac(locimp64, pfacet, 2);
      i32 refs = 0;
      memcpy(&refs, static_cast<u8*>(pfacet) + 8, 4);
      check(refs == 1, "msvcp120 PE64 _Locimp_Addfac installs facet and increments refcount");
      const char utf8_in[] = "A\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80";
      u16 wbuf[16]{};
      const char* fn = nullptr;
      u16* wn = nullptr;
      i32 st_in = 0, st_out = 0;
      i32 r_in = cv_in120(pfacet, &st_in, utf8_in, utf8_in + sizeof(utf8_in) - 1, &fn,
                          wbuf, wbuf + 16, &wn);
      check(r_in == 0 && fn == utf8_in + sizeof(utf8_in) - 1 && wn == wbuf + 5 &&
                wbuf[0] == 0x0041u && wbuf[1] == 0x00E9u && wbuf[2] == 0x20ACu &&
                wbuf[3] == 0xD83Du && wbuf[4] == 0xDE00u,
            "msvcp120 PE64 codecvt<wchar>::in decodes UTF-8 + surrogate pair to UTF-16");
      char back[32]{};
      const u16* wfn = nullptr;
      char* bn = nullptr;
      i32 r_out = cv_out120(pfacet, &st_out, wbuf, wn, &wfn, back, back + sizeof(back), &bn);
      check(r_out == 0 && wfn == wn && bn == back + sizeof(utf8_in) - 1 &&
                memcmp(back, utf8_in, sizeof(utf8_in) - 1) == 0,
            "msvcp120 PE64 codecvt<wchar>::out round-trips UTF-16 + surrogate pair to UTF-8");
    }
    // Clone _Locimp then release both via facet::_Decref in vtable[2]
    u8* locimp_copy = new_locimp(locimp64);
    check(locimp_copy != nullptr && locimp_copy != locimp64,
          "msvcp120 PE64 _New_Locimp clones existing _Locimp");
    if (locimp_copy && pfacet) {
      i32 refs = 0;
      memcpy(&refs, static_cast<u8*>(pfacet) + 8, 4);
      check(refs == 2, "msvcp120 PE64 _New_Locimp clone increments facet refcount to 2");
      void** lvt = *reinterpret_cast<void***>(locimp_copy);
      auto decref = reinterpret_cast<void*(TRT_GUEST_ABI*)(void*)>(lvt[2]);
      auto vdtor = reinterpret_cast<void*(TRT_GUEST_ABI*)(void*, u32)>(lvt[0]);
      if (decref(locimp_copy) == locimp_copy) vdtor(locimp_copy, 1);
      memcpy(&refs, static_cast<u8*>(pfacet) + 8, 4);
      check(refs == 1, "msvcp120 PE64 _Locimp dtor decrefs cloned facet back to 1");
    }
    void** lvt = *reinterpret_cast<void***>(locimp64);
    auto decref = reinterpret_cast<void*(TRT_GUEST_ABI*)(void*)>(lvt[2]);
    auto vdtor = reinterpret_cast<void*(TRT_GUEST_ABI*)(void*, u32)>(lvt[0]);
    if (decref(locimp64) == locimp64) vdtor(locimp64, 1);
  }
  alignas(8) u8 cv_direct[64]{};
  if (cv_ctor120) {
    check(cv_ctor120(cv_direct, 1) == cv_direct, "msvcp120 PE64 codecvt<wchar> direct ctor");
    i32 cv_page = -1;
    memcpy(&cv_page, cv_direct + 16, 4);
    check(cv_page == 0, "msvcp120 PE64 codecvt<wchar> C-locale defaults page=0");
  }

  // ---- 3. PE32 trap-lane dispatch + ABI checks on a real guest context ----
  check(trt_abi_arg_count("msvcp120.dll", "?_New_Locimp@_Locimp@locale@std@@CAPAV123@ABV123@@Z") == 1 &&
            x86_is_cdecl("msvcp120.dll", "?_New_Locimp@_Locimp@locale@std@@CAPAV123@ABV123@@Z") == 1,
        "msvcp120 _New_Locimp cdecl ABI");
  check(trt_abi_arg_count("msvcp120.dll", "?_Locimp_Addfac@_Locimp@locale@std@@CAXPAV123@PAVfacet@23@I@Z") == 3 &&
            x86_is_cdecl("msvcp120.dll", "?_Locimp_Addfac@_Locimp@locale@std@@CAXPAV123@PAVfacet@23@I@Z") == 1,
        "msvcp120 _Locimp_Addfac cdecl ABI");
  check(trt_abi_arg_count("msvcp120.dll", "?in@?$codecvt@_WDH@std@@QBEHAAHPBD1AAPBDPA_W3AAPA_W@Z") == 7 &&
            x86_is_cdecl("msvcp120.dll", "?in@?$codecvt@_WDH@std@@QBEHAAHPBD1AAPBDPA_W3AAPA_W@Z") == 0,
        "msvcp120 codecvt<wchar>::in thiscall ABI");
  check(trt_abi_arg_count("msvcp120.dll", "?tellp@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAE?AV?$fpos@H@2@XZ") == 1 &&
            x86_is_cdecl("msvcp120.dll", "?tellp@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAE?AV?$fpos@H@2@XZ") == 0,
        "msvcp120 basic_ostream::tellp sret thiscall ABI");
  check(trt_abi_arg_count("msvcp120.dll", "?seekoff@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE?AV?$fpos@H@2@_JHH@Z") == 5 &&
            trt_abi_arg_count("msvcp120.dll", "?seekpos@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE?AV?$fpos@H@2@V32@H@Z") == 8,
        "msvcp120 fpos<int> seekoff/seekpos ABIs");

  x86_guest_heap_reset();
  x86_context ctx{};
  x86_cpu_init(&ctx);
  check(x86_mem_commit(&ctx, 0x00010000u, 0x90000u) == 0, "msvcp120 PE32 commit guest");
  ctx.seh_sentinel = 0x00010FF0u;
  x86_mem_write8(&ctx, ctx.seh_sentinel, 0xF4u);
  ctx.regs.esp = 0x0003F000u;
  ctx.regs.eip = 0xF0000030u;
  ctx.regs.fs_base = 0x00030000u;
  x86_mem_write32(&ctx, ctx.regs.fs_base, 0xFFFFFFFFu);
  ctx.running = 1;

  auto call120 = [&](const char* sym, uint32_t self_va, const uint32_t* a, int n) -> uint32_t {
    int on = 0, oc = 0;
    ctx.regs.ecx = self_va;
    ctx.regs.esp = 0x0003F000u;
    x86_mem_write32(&ctx, ctx.regs.esp, 0x00010500u);
    for (int i = 0; i < n; ++i)
      x86_mem_write32(&ctx, ctx.regs.esp + 4u + static_cast<uint32_t>(i * 4), a[i]);
    return x86_dispatch_import(&ctx, -1, "msvcp120.dll", sym, &on, &oc);
  };

  check(call120("?uncaught_exception@std@@YA_NXZ", 0u, nullptr, 0) == 0u,
        "msvcp120 PE32 uncaught_exception returns 0");

  // streambuf ctor + sputc/sputn/sgetc/sbumpc/snextc/sgetn + seekoff/seekpos
  const uint32_t g_sb = 0x00020000u;
  const uint32_t g_wbuf = 0x00020200u;
  const uint32_t g_rbuf = 0x00020300u;
  const uint32_t g_out = 0x00020400u;
  const uint32_t g_fpos = 0x00020480u;
  check(call120("??0?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAE@XZ", g_sb, nullptr, 0) == g_sb,
        "msvcp120 PE32 streambuf ctor");
  {
    uint32_t pa[3] = {g_wbuf, g_wbuf, g_wbuf + 64u};
    call120("?setp@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEXPAD00@Z", g_sb, pa, 3);
    uint32_t ch = 'H';
    check(call120("?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHD@Z", g_sb, &ch, 1) == 'H',
          "msvcp120 PE32 sputc");
    memcpy(ctx.mem.base + g_wbuf + 32u, "ello", 4);
    uint32_t sa[3] = {g_wbuf + 32u, 4u, 0u};
    uint32_t lo = call120("?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAE_JPBD_J@Z", g_sb, sa, 3);
    check(lo == 4u && ctx.regs.edx == 0u && memcmp(ctx.mem.base + g_wbuf, "Hello", 5) == 0,
          "msvcp120 PE32 sputn writes guest buffer");
  }
  {
    memcpy(ctx.mem.base + g_rbuf, "abcdef", 6);
    uint32_t ga[3] = {g_rbuf, g_rbuf, g_rbuf + 6u};
    call120("?setg@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEXPAD00@Z", g_sb, ga, 3);
    check(call120("?sgetc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHXZ", g_sb, nullptr, 0) == 'a' &&
              call120("?sbumpc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHXZ", g_sb, nullptr, 0) == 'a' &&
              call120("?snextc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHXZ", g_sb, nullptr, 0) == 'c',
          "msvcp120 PE32 streambuf sgetc/sbumpc/snextc");
    uint32_t sga[3] = {g_out, 4u, 0u};
    uint32_t got_n = call120("?sgetn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAE_JPAD_J@Z", g_sb, sga, 3);
    check(got_n == 4u && ctx.regs.edx == 0u && memcmp(ctx.mem.base + g_out, "cdef", 4) == 0,
          "msvcp120 PE32 streambuf sgetn");
    // seekoff/seekpos return INVALID fpos<int> by design (non-seekable base streambuf)
    x86_mem_write32(&ctx, g_fpos + 16u, 77u);
    uint32_t sk[5] = {g_fpos, 2u, 0u, 0u, 1u};
    check(call120("?seekoff@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE?AV?$fpos@H@2@_JHH@Z",
                  g_sb, sk, 5) == g_fpos,
          "msvcp120 PE32 streambuf seekoff returns sret");
    test_fpos_int fp32{};
    memcpy(&fp32, ctx.mem.base + g_fpos, sizeof(fp32));
    check(fp32.off == -1 && fp32.pos == 0 && fp32.state == 0,
          "msvcp120 PE32 seekoff returns invalid fpos<int> with zeroed state");
    uint32_t sp[8] = {g_fpos, 5u, 0u, 0u, 0u, 0u, 0u, 1u};
    call120("?seekpos@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE?AV?$fpos@H@2@V32@H@Z",
            g_sb, sp, 8);
    memcpy(&fp32, ctx.mem.base + g_fpos, sizeof(fp32));
    check(fp32.off == -1 && fp32.pos == 0 && fp32.state == 0,
          "msvcp120 PE32 seekpos returns invalid fpos<int>");
  }

  // basic_ios + basic_istream ctor, _Ipfx, get, operator>>(float/double), vbase_dtor
  const uint32_t g_ios = 0x00020500u;
  const uint32_t g_is = 0x00020600u;
  const uint32_t g_os = 0x00020700u;
  check(call120("??0?$basic_ios@DU?$char_traits@D@std@@@std@@IAE@XZ", g_ios, nullptr, 0) == g_ios,
        "msvcp120 PE32 basic_ios ctor");
  {
    uint32_t wa = 'Z';
    check(call120("?widen@?$basic_ios@DU?$char_traits@D@std@@@std@@QBEDD@Z", g_ios, &wa, 1) == 'Z',
          "msvcp120 PE32 basic_ios::widen");
  }
  {
    const char in_txt[] = " \tA 3.5 -2.25";
    memcpy(ctx.mem.base + g_rbuf, in_txt, sizeof(in_txt));
    uint32_t ga[3] = {g_rbuf, g_rbuf, g_rbuf + static_cast<uint32_t>(sizeof(in_txt) - 1)};
    call120("?setg@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEXPAD00@Z", g_sb, ga, 3);
    uint32_t ia[3] = {g_sb, 0u, 1u};
    check(call120("??0?$basic_istream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z",
                  g_is, ia, 3) == g_is,
          "msvcp120 PE32 basic_istream ctor");
    uint32_t noskip = 0u;
    check(call120("?_Ipfx@?$basic_istream@DU?$char_traits@D@std@@@std@@QAE_N_N@Z", g_is, &noskip, 1) == 1u,
          "msvcp120 PE32 basic_istream::_Ipfx skips whitespace");
    check(call120("?get@?$basic_istream@DU?$char_traits@D@std@@@std@@QAEHXZ", g_is, nullptr, 0) == 'A' &&
              x86_mem_read32(&ctx, g_is + 8u) == 1u,
          "msvcp120 PE32 basic_istream::get reads 'A' and sets gcount=1");
    const uint32_t g_flt = 0x00020800u, g_dbl = 0x00020810u;
    check(call120("??5?$basic_istream@DU?$char_traits@D@std@@@std@@QAEAAV01@AAM@Z", g_is, &g_flt, 1) == g_is &&
              call120("??5?$basic_istream@DU?$char_traits@D@std@@@std@@QAEAAV01@AAN@Z", g_is, &g_dbl, 1) == g_is,
          "msvcp120 PE32 basic_istream::operator>>(float&/double&) returns *this");
    float fv = 0.0f;
    double dv = 0.0;
    memcpy(&fv, ctx.mem.base + g_flt, 4);
    memcpy(&dv, ctx.mem.base + g_dbl, 8);
    check(std::fabs(fv - 3.5f) < 1e-6f && std::fabs(dv - (-2.25)) < 1e-9,
          "msvcp120 PE32 istream operator>> parses C-locale float 3.5 and double -2.25");
    call120("??_D?$basic_istream@DU?$char_traits@D@std@@@std@@QAEXXZ", g_is, nullptr, 0);
    check(x86_mem_read32(&ctx, g_is + 24u + 48u) == 0u,
          "msvcp120 PE32 basic_istream vbase dtor clears basic_ios locale ptr");
  }

  // basic_ostream ctor + put + operator<<(ushort/uint/bool/func) + tellp
  {
    uint32_t pa[3] = {g_wbuf, g_wbuf, g_wbuf + 64u};
    call120("?setp@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEXPAD00@Z", g_sb, pa, 3);
    memset(ctx.mem.base + g_wbuf, 0, 64);
    uint32_t oa[3] = {g_sb, 0u, 1u};
    check(call120("??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z",
                  g_os, oa, 3) == g_os,
          "msvcp120 PE32 basic_ostream ctor");
    uint32_t putc_a = '>';
    call120("?put@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV12@D@Z", g_os, &putc_a, 1);
    uint32_t us_a = 42u;
    call120("??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@G@Z", g_os, &us_a, 1);
    uint32_t comma_a = ',';
    call120("?put@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV12@D@Z", g_os, &comma_a, 1);
    uint32_t ui_a = 1234u;
    call120("??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@I@Z", g_os, &ui_a, 1);
    call120("?put@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV12@D@Z", g_os, &comma_a, 1);
    uint32_t b_a = 1u;
    call120("??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@_N@Z", g_os, &b_a, 1);
    check(strcmp(reinterpret_cast<const char*>(ctx.mem.base + g_wbuf), ">42,1234,1") == 0,
          "msvcp120 PE32 basic_ostream put + operator<<(ushort/uint/bool)");

    // Guest manipulator: mov eax, [esp+4]; ret
    const uint32_t g_manip = 0x00012200u;
    const uint8_t manip_code[5] = {0x8B, 0x44, 0x24, 0x04, 0xC3};
    memcpy(ctx.mem.base + g_manip, manip_code, sizeof(manip_code));
    check(call120("??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@P6AAAV01@AAV01@@Z@Z",
                  g_os, &g_manip, 1) == g_os,
          "msvcp120 PE32 basic_ostream operator<<(ostream&(*)(ostream&)) invokes guest callback");

    x86_mem_write32(&ctx, g_fpos + 16u, 55u);
    check(call120("?tellp@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAE?AV?$fpos@H@2@XZ",
                  g_os, &g_fpos, 1) == g_fpos,
          "msvcp120 PE32 basic_ostream::tellp returns sret");
    test_fpos_int fp32{};
    memcpy(&fp32, ctx.mem.base + g_fpos, sizeof(fp32));
    check(fp32.off == -1 && fp32.pos == 0 && fp32.state == 0,
          "msvcp120 PE32 basic_ostream::tellp returns invalid 24-byte fpos<int> with state=0");
  }

  // _Yarn op= + _Locimp create & addfac + codecvt<wchar> in/out round-trip on PE32
  {
    const uint32_t g_yarn = 0x00020840u;
    const uint32_t g_str = 0x00020860u;
    memcpy(ctx.mem.base + g_str, "en_US.UTF-8", 12);
    x86_mem_write32(&ctx, g_yarn, 0u);
    x86_mem_write32(&ctx, g_yarn + 4u, 0u);
    check(call120("??4?$_Yarn@D@std@@QAEAAV01@PBD@Z", g_yarn, &g_str, 1) == g_yarn,
          "msvcp120 PE32 _Yarn::operator=");
    const uint32_t dup_va = x86_mem_read32(&ctx, g_yarn);
    check(dup_va != 0u && dup_va != g_str &&
              strcmp(reinterpret_cast<const char*>(ctx.mem.base + dup_va), "en_US.UTF-8") == 0,
          "msvcp120 PE32 _Yarn::operator= allocates guest copy");

    const uint32_t zero = 0u;
    const uint32_t g_locimp = call120("?_New_Locimp@_Locimp@locale@std@@CAPAV123@ABV123@@Z", 0u, &zero, 1);
    check(g_locimp != 0u && x86_mem_read32(&ctx, g_locimp + 4u) == 1u,
          "msvcp120 PE32 _New_Locimp creates guest _Locimp");
    if (g_locimp) {
      call120("??4?$_Yarn@D@std@@QAEAAV01@PBD@Z", g_locimp + 24u, &g_str, 1);
      const uint32_t g_loc = 0x00020880u;
      const uint32_t g_pfacet = 0x00020884u;
      x86_mem_write32(&ctx, g_loc, g_locimp);
      x86_mem_write32(&ctx, g_pfacet, 0u);
      uint32_t gca[2] = {g_pfacet, g_loc};
      const uint32_t cat = call120("?_Getcat@?$codecvt@_WDH@std@@SAIPAPBVfacet@locale@2@PBV42@@Z", 0u, gca, 2);
      const uint32_t g_cvt = x86_mem_read32(&ctx, g_pfacet);
      check(cat == 2u && g_cvt != 0u, "msvcp120 PE32 codecvt::_Getcat builds guest facet");
      if (g_cvt) {
        uint32_t afa[3] = {g_locimp, g_cvt, 2u};
        call120("?_Locimp_Addfac@_Locimp@locale@std@@CAXPAV123@PAVfacet@23@I@Z", 0u, afa, 3);
        check(x86_mem_read32(&ctx, g_cvt + 4u) == 1u,
              "msvcp120 PE32 _Locimp_Addfac stores facet and increments refcount");

        const char u8src[] = "Z\xC3\xA9\xF0\x9F\x98\x80";
        const uint32_t g_u8 = 0x00020900u, g_u16 = 0x00020940u, g_u8b = 0x00020980u;
        const uint32_t g_st = 0x000209C0u, g_fn = 0x000209C4u, g_tn = 0x000209C8u;
        memcpy(ctx.mem.base + g_u8, u8src, sizeof(u8src) - 1);
        x86_mem_write32(&ctx, g_st, 0u);
        uint32_t ina[7] = {g_st, g_u8, g_u8 + static_cast<uint32_t>(sizeof(u8src) - 1),
                           g_fn, g_u16, g_u16 + 32u, g_tn};
        const uint32_t r_in = call120("?in@?$codecvt@_WDH@std@@QBEHAAHPBD1AAPBDPA_W3AAPA_W@Z", g_cvt, ina, 7);
        const uint32_t u16_end = x86_mem_read32(&ctx, g_tn);
        check(r_in == 0u && x86_mem_read32(&ctx, g_fn) == g_u8 + sizeof(u8src) - 1 &&
                  u16_end == g_u16 + 8u &&
                  x86_mem_read16(&ctx, g_u16) == 0x005Au &&
                  x86_mem_read16(&ctx, g_u16 + 2u) == 0x00E9u &&
                  x86_mem_read16(&ctx, g_u16 + 4u) == 0xD83Du &&
                  x86_mem_read16(&ctx, g_u16 + 6u) == 0xDE00u,
              "msvcp120 PE32 codecvt<wchar>::in UTF-8 -> UTF-16 with surrogate pair");

        uint32_t outa[7] = {g_st, g_u16, u16_end, g_fn, g_u8b, g_u8b + 32u, g_tn};
        const uint32_t r_out = call120("?out@?$codecvt@_WDH@std@@QBEHAAHPB_W1AAPB_WPAD3AAPAD@Z", g_cvt, outa, 7);
        check(r_out == 0u && x86_mem_read32(&ctx, g_fn) == u16_end &&
                  x86_mem_read32(&ctx, g_tn) == g_u8b + sizeof(u8src) - 1 &&
                  memcmp(ctx.mem.base + g_u8b, u8src, sizeof(u8src) - 1) == 0,
              "msvcp120 PE32 codecvt<wchar>::out UTF-16 -> UTF-8 round-trip");
      }
      uint32_t fl_del = 1u;
      call120("??_E_Locimp@locale@std@@MAEPAXI@Z", g_locimp, &fl_del, 1);
    }
    const uint32_t null_va = 0u;
    call120("??4?$_Yarn@D@std@@QAEAAV01@PBD@Z", g_yarn, &null_va, 1);
    check(x86_mem_read32(&ctx, g_yarn) == 0u, "msvcp120 PE32 _Yarn::operator=(nullptr) clears");
  }

  // PE32 cout/cerr + _FInf/_FNan/_Inf/_Nan DATA exports + x86_patch_pe32_data_imports
  {
    const uint32_t img_va = 0x00080000u;
    const uint32_t img_sz = 0x2000u;
    std::vector<u8> pe32;
    init_minimal_pe32(pe32, img_sz);
    auto* nt32 = reinterpret_cast<trt_nt_headers32*>(pe32.data() + 0x80);
    // 3 descriptors: MSVCP120.dll (mixed case), msvcp120.dll (already-real-VA guard), terminator
    const u32 desc_rva = 0x1000u;
    nt32->optional_header.directories[TRT_PE_DIR_IMPORT] = {
        desc_rva, u32(3 * sizeof(trt_import_descriptor))};
    auto* descs = reinterpret_cast<trt_import_descriptor*>(pe32.data() + desc_rva);

    const char* const data_syms[9] = {
        "??_7?$codecvt@_WDH@std@@6B@",
        "??_7codecvt_base@std@@6B@",
        "?cout@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A",
        "?cerr@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A",
        "?id@?$codecvt@_WDH@std@@2V0locale@2@A",
        "_FInf",
        "_FNan",
        "_Inf",
        "_Nan",
    };
    const char* const fn_sym = "?uncaught_exception@std@@YA_NXZ";

    u32 str_cur = 0x1300u;
    auto put_str = [&](const char* s) -> u32 {
      const u32 r = str_cur;
      const size_t n = strlen(s) + 1;
      memcpy(pe32.data() + r, s, n);
      str_cur += u32((n + 3u) & ~size_t(3u));
      return r;
    };
    auto put_ibn = [&](const char* s) -> u32 {
      const u32 r = str_cur;
      memset(pe32.data() + r, 0, 2);
      const size_t n = strlen(s) + 1;
      memcpy(pe32.data() + r + 2u, s, n);
      str_cur += u32((2u + n + 3u) & ~size_t(3u));
      return r;
    };
    auto wr32 = [&](u32 rva, u32 v) { memcpy(pe32.data() + rva, &v, 4); };

    const u32 ilt1_rva = 0x1100u, iat1_rva = 0x1180u;
    const u32 ilt2_rva = 0x1200u, iat2_rva = 0x1220u;
    descs[0].original_first_thunk = ilt1_rva;
    descs[0].name = put_str("MSVCP120.dll");
    descs[0].first_thunk = iat1_rva;
    descs[1].original_first_thunk = ilt2_rva;
    descs[1].name = put_str("msvcp120.dll");
    descs[1].first_thunk = iat2_rva;

    u32 trap_fn_slot = trt_pe32_bind_dynamic("msvcp120.dll", fn_sym, 0, nullptr);
    for (u32 i = 0; i < 9; ++i) {
      wr32(ilt1_rva + i * 4u, put_ibn(data_syms[i]));
      wr32(iat1_rva + i * 4u, trt_pe32_bind_dynamic("msvcp120.dll", data_syms[i], 0, nullptr));
    }
    wr32(ilt1_rva + 9u * 4u, put_ibn(fn_sym));
    wr32(iat1_rva + 9u * 4u, trap_fn_slot);
    wr32(ilt1_rva + 10u * 4u, 0x80000005u);  // ordinal import (skipped)
    wr32(iat1_rva + 10u * 4u, trt_pe32_bind_dynamic("msvcp120.dll", "#5", 5, nullptr));

    // Second descriptor has a pre-bound non-trap VA (must never be clobbered)
    const u32 real_va_sentinel = 0x12345678u;
    wr32(ilt2_rva, put_ibn("_Nan"));
    wr32(iat2_rva, real_va_sentinel);

    memcpy(ctx.mem.base + img_va, pe32.data(), pe32.size());
    x86_patch_pe32_data_imports(&ctx, img_va, img_sz);

    u32 patched[9]{};
    for (u32 i = 0; i < 9; ++i) {
      patched[i] = x86_mem_read32(&ctx, img_va + iat1_rva + i * 4u);
      check(patched[i] != 0u && !trt_pe32_is_trap(patched[i]),
            "msvcp120 PE32 IAT data slot patched from trap to real guest VA");
    }
    check(x86_mem_read32(&ctx, img_va + iat1_rva + 9u * 4u) == trap_fn_slot,
          "msvcp120 PE32 IAT function trap left untouched");
    check(x86_mem_read32(&ctx, img_va + iat2_rva) == real_va_sentinel,
          "msvcp120 PE32 non-trap IAT slot never clobbered");

    // Idempotent re-run
    x86_patch_pe32_data_imports(&ctx, img_va, img_sz);
    bool same = true;
    for (u32 i = 0; i < 9; ++i) {
      if (x86_mem_read32(&ctx, img_va + iat1_rva + i * 4u) != patched[i]) same = false;
    }
    check(same, "x86_patch_pe32_data_imports is idempotent");

    // Malformed / unmapped guards
    x86_patch_pe32_data_imports(&ctx, 0x000F0000u, img_sz);
    x86_patch_pe32_data_imports(&ctx, img_va, 16u);
    check(ctx.execution == X86_EXEC_OK, "x86_patch_pe32_data_imports handles bad inputs silently");

    // Verify patched DATA objects' contents and usability
    check(trt_pe32_is_trap(x86_mem_read32(&ctx, patched[0])) &&
              trt_pe32_is_trap(x86_mem_read32(&ctx, patched[1])),
          "msvcp120 PE32 patched codecvt vtables contain valid slot traps");
    const uint32_t cout_va = patched[2], cerr_va = patched[3], id_va = patched[4];
    check(x86_mem_read32(&ctx, id_va) == 0u, "msvcp120 PE32 codecvt::id guest cell readable");
    check(x86_mem_read32(&ctx, cout_va + 8u + 56u) != 0u &&
              x86_mem_read32(&ctx, cerr_va + 8u + 60u) == cout_va &&
              (x86_mem_read32(&ctx, cerr_va + 8u + 20u) & 0x0002u) != 0u &&
              call120("?flush@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV12@XZ",
                      cout_va, nullptr, 0) == cout_va,
          "msvcp120 PE32 cout/cerr DATA objects initialized, tied, unitbuf, and usable");
    call120("?tellp@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAE?AV?$fpos@H@2@XZ",
            cout_va, &g_fpos, 1);
    test_fpos_int fp_cout{};
    memcpy(&fp_cout, ctx.mem.base + g_fpos, sizeof(fp_cout));
    check(fp_cout.off == -1 && fp_cout.pos == 0 && fp_cout.state == 0,
          "msvcp120 PE32 cout::tellp returns invalid fpos<int>");

    const uint32_t finf_bits = x86_mem_read32(&ctx, patched[5]);
    const uint32_t fnan_bits = x86_mem_read32(&ctx, patched[6]);
    uint64_t inf_bits = 0, nan_bits = 0;
    memcpy(&inf_bits, ctx.mem.base + patched[7], 8);
    memcpy(&nan_bits, ctx.mem.base + patched[8], 8);
    check(finf_bits == 0x7f800000u && fnan_bits == 0x7fc00000u &&
              inf_bits == 0x7ff0000000000000ULL && nan_bits == 0x7ff8000000000000ULL,
          "msvcp120 PE32 _FInf/_FNan/_Inf/_Nan guest bit patterns");
  }

  x86_guest_heap_reset();
  x86_mem_free(&ctx);
}

static u64 rd64_raw(const u8* p) {
  u64 v = 0;
  memcpy(&v, p, sizeof(v));
  return v;
}

static u32 rd32_raw(const u8* p) {
  u32 v = 0;
  memcpy(&v, p, sizeof(v));
  return v;
}

static void init_minimal_pe64(std::vector<u8>& buf, u32 size_of_image) {
  buf.assign(size_of_image, 0);
  auto* dos = reinterpret_cast<trt_dos_header*>(buf.data());
  dos->e_magic = 0x5A4D;
  dos->e_lfanew = 0x80;
  auto* nt = reinterpret_cast<trt_nt_headers64*>(buf.data() + 0x80);
  nt->signature = 0x00004550u;
  nt->file_header.machine = TRT_PE_MACHINE_X64;
  nt->file_header.number_of_sections = 1;
  nt->file_header.size_of_optional_header = sizeof(trt_optional_header64);
  nt->file_header.characteristics = 0x0022u;  // EXECUTABLE_IMAGE | LARGE_ADDRESS_AWARE
  nt->optional_header.magic = TRT_PE_OPT64_MAGIC;
  nt->optional_header.image_base = 0x140000000ull;
  nt->optional_header.section_alignment = 0x1000;
  nt->optional_header.file_alignment = 0x200;
  nt->optional_header.size_of_image = size_of_image;
  nt->optional_header.size_of_headers = 0x400;
  nt->optional_header.dll_characteristics = 0x0040u;  // DYNAMIC_BASE (relocates cleanly)
  nt->optional_header.number_of_rva_and_sizes = TRT_PE_NUM_DIRECTORIES;
  auto* sec = reinterpret_cast<trt_section_header*>(
      buf.data() + 0x80 + sizeof(trt_nt_headers64));
  memcpy(sec->name, ".rdata\0\0", 8);
  sec->virtual_address = 0x1000;
  sec->virtual_size = size_of_image - 0x1000;
  sec->pointer_to_raw_data = 0x1000;
  sec->size_of_raw_data = size_of_image - 0x1000;
  sec->characteristics = TRT_SCN_CNT_DATA | TRT_SCN_MEM_READ | TRT_SCN_MEM_WRITE;
}

static void init_minimal_pe32(std::vector<u8>& buf, u32 size_of_image) {
  buf.assign(size_of_image, 0);
  auto* dos = reinterpret_cast<trt_dos_header*>(buf.data());
  dos->e_magic = 0x5A4D;
  dos->e_lfanew = 0x80;
  auto* nt = reinterpret_cast<trt_nt_headers32*>(buf.data() + 0x80);
  nt->signature = 0x00004550u;
  nt->file_header.machine = TRT_PE_MACHINE_I386;
  nt->file_header.number_of_sections = 1;
  nt->file_header.size_of_optional_header = sizeof(trt_optional_header32);
  nt->file_header.characteristics = 0x0102u;  // EXECUTABLE_IMAGE | 32BIT_MACHINE
  nt->optional_header.magic = TRT_PE_OPT32_MAGIC;
  nt->optional_header.image_base = 0x10000000u;
  nt->optional_header.section_alignment = 0x1000;
  nt->optional_header.file_alignment = 0x200;
  nt->optional_header.size_of_image = size_of_image;
  nt->optional_header.size_of_headers = 0x400;
  nt->optional_header.dll_characteristics = 0x0040u;  // DYNAMIC_BASE
  nt->optional_header.number_of_rva_and_sizes = TRT_PE_NUM_DIRECTORIES;
  auto* sec = reinterpret_cast<trt_section_header*>(
      buf.data() + 0x80 + sizeof(trt_nt_headers32));
  memcpy(sec->name, ".rdata\0\0", 8);
  sec->virtual_address = 0x1000;
  sec->virtual_size = size_of_image - 0x1000;
  sec->pointer_to_raw_data = 0x1000;
  sec->size_of_raw_data = size_of_image - 0x1000;
  sec->characteristics = TRT_SCN_CNT_DATA | TRT_SCN_MEM_READ | TRT_SCN_MEM_WRITE;
}

static void test_delay_import_handle_binding(const trt_backend* be) {
  trt_resolver rs{};
  trt_resolver_default(&rs);

  // 1) Map a real PE64 guest DLL and register it in g_images.
  std::vector<u8> dll_buf;
  init_minimal_pe64(dll_buf, 0x2000);
  trt_image* guest_dll = nullptr;
  check(trt_map_pe(be, &rs, dll_buf.data(), dll_buf.size(), &guest_dll) == TRT_OK &&
            guest_dll != nullptr,
        "delay-bind: minimal PE64 guest DLL maps cleanly");
  if (!guest_dll) return;
  trt_images_register_alias(guest_dll, "delay_loaded_guest.dll");
  void* expected_guest_handle = trt_images_handle(guest_dll);
  check(expected_guest_handle != nullptr, "delay-bind: guest DLL has image handle");

  // 2) Build a PE64 image with 4 delay descriptors in .rdata (RVA >= 0x1000):
  //    [0] delay_loaded_guest.dll -> real guest handle
  //    [1] kernel32.dll -> synthetic handle (GetCurrentProcessId callable/resolvable)
  //    [2] api-ms-win-core-synch-l1-2-0.dll -> apiset-redirected synthetic handle
  //    [3] no_such_delay_xyz.dll -> genuinely absent -> NULL handle until called
  std::vector<u8> pe64;
  init_minimal_pe64(pe64, 0x2000);
  auto* nt64 = reinterpret_cast<trt_nt_headers64*>(pe64.data() + 0x80);
  const u32 desc_rva = 0x1000;
  nt64->optional_header.directories[TRT_PE_DIR_DELAY_IMPORT] = {
      desc_rva, u32(5 * sizeof(trt_delayload_descriptor))};
  auto* descs = reinterpret_cast<trt_delayload_descriptor*>(pe64.data() + desc_rva);

  u32 str_cursor = 0x1200;
  auto write_str = [&](const char* s) -> u32 {
    const u32 rva = str_cursor;
    const size_t len = strlen(s) + 1;
    memcpy(pe64.data() + rva, s, len);
    str_cursor += u32((len + 7) & ~size_t(7));
    return rva;
  };
  u32 mod_rvas[4] = {0x1100, 0x1110, 0x1120, 0x1130};
  u32 iat_rvas[4] = {0x1140, 0x1150, 0x1160, 0x1170};
  u32 int_rvas[4] = {0x1180, 0x1190, 0x11A0, 0x11B0};
  const char* names[4] = {"delay_loaded_guest.dll", "kernel32.dll",
                          "api-ms-win-core-synch-l1-2-0.dll",
                          "no_such_delay_xyz.dll"};
  for (int i = 0; i < 4; ++i) {
    descs[i].attributes = 1;  // RVA-based
    descs[i].name_rva = write_str(names[i]);
    descs[i].module_handle_rva = mod_rvas[i];
    descs[i].iat_rva = iat_rvas[i];
    descs[i].int_rva = int_rvas[i];
  }
  // Terminate IAT/INT with 0 except give kernel32.dll a real INT entry so we
  // confirm GetProcAddress works through the bound synthetic handle too.
  u32 hint_k32_rva = str_cursor;
  memset(pe64.data() + hint_k32_rva, 0, 2);
  memcpy(pe64.data() + hint_k32_rva + 2, "GetCurrentProcessId", 20);
  str_cursor += 32;
  u64 k32_thunk = hint_k32_rva;
  memcpy(pe64.data() + int_rvas[1], &k32_thunk, 8);

  trt_image* exe64 = nullptr;
  check(trt_map_pe(be, &rs, pe64.data(), pe64.size(), &exe64) == TRT_OK &&
            exe64 != nullptr,
        "delay-bind: PE64 delay-import test image maps cleanly");
  if (exe64) {
    // Lazy delay-load contract: at map time NOTHING is resolved -- every
    // module-handle slot is NULL (the old 0x1000 sentinel is gone) and
    // the IAT slot is armed with a trampoline. The handle binds at
    // first call, exactly as on Windows.
    check(rd64_raw(exe64->base + mod_rvas[0]) == 0 &&
              rd64_raw(exe64->base + mod_rvas[1]) == 0 &&
              rd64_raw(exe64->base + mod_rvas[2]) == 0 &&
              rd64_raw(exe64->base + mod_rvas[3]) == 0,
          "delay-bind PE64: module-handle slots NULL at map (lazy, no sentinel)");
    const u64 iat_k32 = rd64_raw(exe64->base + iat_rvas[1]);
    check(iat_k32 != 0,
          "delay-bind PE64: kernel32 delay IAT armed at map");
    // First-call binding (via the delayimp helper, the same bind the
    // trampoline performs; this test backend's protect is a no-op so
    // the trampoline page itself is NX here) binds the real
    // implementation and sets the module-handle slot.
    auto helper = resolve_fn<void*(TRT_STDCALL*)(const void*, void**)>(
        "delayimp.dll", "__delayLoadHelper2");
    void* bound = helper ? helper(exe64->base + desc_rva +
                                      sizeof(trt_delayload_descriptor),
                                  reinterpret_cast<void**>(
                                      exe64->base + iat_rvas[1]))
                         : nullptr;
    check(bound != nullptr &&
              bound == trt_resolve_export("kernel32.dll",
                                          "GetCurrentProcessId", 0),
          "delay-bind PE64: first-call bind reaches real GetCurrentProcessId");
    const u64 h_k32 = rd64_raw(exe64->base + mod_rvas[1]);
    check(h_k32 != 0 && h_k32 != 0x1000 &&
              trt_images_is_synthetic(reinterpret_cast<void*>(uintptr_t(h_k32))),
          "delay-bind PE64: known system module binds synthetic handle at first call");
    auto proc = resolve_fn<void*(TRT_STDCALL*)(void*, const char*)>(
        "kernel32.dll", "GetProcAddress");
    check(proc &&
              proc(reinterpret_cast<void*>(uintptr_t(h_k32)), "GetCurrentProcessId") ==
                  trt_resolve_export("kernel32.dll", "GetCurrentProcessId", 0),
          "delay-bind PE64: bound synthetic slot resolves exports via GetProcAddress");
    check(rd64_raw(exe64->base + iat_rvas[1]) ==
              (u64)(uintptr_t)trt_resolve_export("kernel32.dll",
                                                 "GetCurrentProcessId", 0),
          "delay-bind PE64: IAT patched to real fn after first call");
    // Descriptors never called keep NULL handles -- guest DLL, apiset
    // and genuinely absent alike; no fake/sentinel handle is invented.
    check(rd64_raw(exe64->base + mod_rvas[0]) == 0 &&
              rd64_raw(exe64->base + mod_rvas[2]) == 0 &&
              rd64_raw(exe64->base + mod_rvas[3]) == 0,
          "delay-bind PE64: uncalled delay DLLs keep NULL handle (no 0x1000)");
    (void)expected_guest_handle;
    trt_unmap(be, exe64);
  }

  // 3) PE32 delay-import handle binding: registered PE32 image guest_base vs
  //    genuinely absent 0x1000 fallback.
  static trt_image pe32_dep{};
  pe32_dep.is_pe32 = 1;
  pe32_dep.guest_base = 0x12340000u;
  pe32_dep.size_of_image = 0x1000;
  trt_images_register_alias(&pe32_dep, "delay_pe32_guest.dll");

  std::vector<u8> pe32;
  init_minimal_pe32(pe32, 0x2000);
  auto* nt32 = reinterpret_cast<trt_nt_headers32*>(pe32.data() + 0x80);
  nt32->optional_header.directories[TRT_PE_DIR_DELAY_IMPORT] = {
      0x1000, u32(3 * sizeof(trt_delayload_descriptor))};
  auto* d32 = reinterpret_cast<trt_delayload_descriptor*>(pe32.data() + 0x1000);
  memcpy(pe32.data() + 0x1200, "delay_pe32_guest.dll", 21);
  memcpy(pe32.data() + 0x1240, "no_such_delay32_xyz.dll", 24);
  d32[0].attributes = 1;
  d32[0].name_rva = 0x1200;
  d32[0].module_handle_rva = 0x1100;
  d32[0].iat_rva = 0x1120;
  d32[0].int_rva = 0x1140;
  d32[1].attributes = 1;
  d32[1].name_rva = 0x1240;
  d32[1].module_handle_rva = 0x1104;
  d32[1].iat_rva = 0x1124;
  d32[1].int_rva = 0x1144;

  trt_image* exe32 = nullptr;
  check(trt_map_pe(be, &rs, pe32.data(), pe32.size(), &exe32) == TRT_OK &&
            exe32 != nullptr,
        "delay-bind: PE32 delay-import test image maps cleanly");
  if (exe32) {
    // Lazy PE32 contract: module-handle slots start 0 (sentinel gone),
    // delay traps arm unresolved and bind at first dispatch.
    check(rd32_raw(exe32->base + 0x1100) == 0u &&
              rd32_raw(exe32->base + 0x1104) == 0u,
          "delay-bind PE32: module-handle slots 0 at map (lazy, no sentinel)");
    trt_unmap(be, exe32);
  }
}

// Bind the same x87 intrinsic through import and delay descriptors, using
// a resolver with no native DLL available. Neither IAT may point at host code.
static void test_ci_image_binding(const trt_backend* be) {
  std::vector<u8> file;
  init_minimal_pe32(file, 0x2000);
  auto* nt = reinterpret_cast<trt_nt_headers32*>(file.data() + 0x80);
  nt->optional_header.directories[TRT_PE_DIR_IMPORT] = {0x1000, 2 * sizeof(trt_import_descriptor)};
  nt->optional_header.directories[TRT_PE_DIR_DELAY_IMPORT] = {0x1050, 2 * sizeof(trt_delayload_descriptor)};
  auto* imp = reinterpret_cast<trt_import_descriptor*>(file.data() + 0x1000);
  imp->name = 0x1200;
  imp->original_first_thunk = 0x1100;
  imp->first_thunk = 0x1120;
  auto* delay = reinterpret_cast<trt_delayload_descriptor*>(file.data() + 0x1050);
  delay->attributes = 1;
  delay->name_rva = imp->name;
  delay->int_rva = 0x1100;
  delay->iat_rva = 0x1140;
  delay->module_handle_rva = 0x1160;
  strcpy(reinterpret_cast<char*>(file.data() + 0x1200), "MsVcR120.DLL");
  const u32 hint = 0x1250;
  memcpy(file.data() + 0x1100, &hint, 4);
  strcpy(reinterpret_cast<char*>(file.data() + hint + 2), "_CIsqrt");

  trt_resolver resolver{};
  resolver.resolve = [](void*, const char*, const char*, u16) -> void* { return nullptr; };
  trt_image* image = nullptr;
  check(trt_map_pe(be, &resolver, file.data(), file.size(), &image) == TRT_OK && image,
        "static and delayed x87 fixture maps");
  if (!image) return;
  const u32 eager = rd32_raw(image->base + 0x1120);
  const u32 delayed = rd32_raw(image->base + 0x1140);
  check(trt_pe32_is_trap(eager) && delayed == eager, "both x87 IATs share the interpreter binding");
  if (trt_pe32_is_trap(eager)) {
    void* target = trt_pe32_trap_host_fn(int((eager - TRT_PE32_TRAP_BASE) / 4));
    check(target && target != &trt_pe32_missing_import_marker, "x87 import binds a known interpreter implementation");
  }
  trt_unmap(be, image);
}

static void test_forwarded_ordinal_export(const trt_backend* be) {
  std::vector<u8> buf;
  init_minimal_pe64(buf, 0x2000);
  auto* nt = reinterpret_cast<trt_nt_headers64*>(buf.data() + 0x80);
  const u32 ed_rva = 0x1000;
  const u32 ed_sz = 0x200;
  nt->optional_header.directories[TRT_PE_DIR_EXPORT] = {ed_rva, ed_sz};

  // Export directory at 0x1000 (sorted names: "BadOrdFwd" < "FwdInetNtoa")
  auto wr32 = [&](u32 rva, u32 v) { memcpy(buf.data() + rva, &v, 4); };
  auto wr16 = [&](u32 rva, u16 v) { memcpy(buf.data() + rva, &v, 2); };
  wr32(ed_rva + 16, 1);       // Base
  wr32(ed_rva + 20, 2);       // NumberOfFunctions
  wr32(ed_rva + 24, 2);       // NumberOfNames
  wr32(ed_rva + 28, 0x1040);  // AddressOfFunctions
  wr32(ed_rva + 32, 0x1050);  // AddressOfNames
  wr32(ed_rva + 36, 0x1060);  // AddressOfNameOrdinals

  // Forwarder strings inside [ed_rva, ed_rva + ed_sz)
  memcpy(buf.data() + 0x1080, "wsock32.#0", 11);
  memcpy(buf.data() + 0x10A0, "wsock32.#12", 12);
  wr32(0x1040, 0x1080);
  wr32(0x1044, 0x10A0);

  // Names and ordinals
  memcpy(buf.data() + 0x1200, "BadOrdFwd", 10);
  memcpy(buf.data() + 0x1220, "FwdInetNtoa", 12);
  wr32(0x1050, 0x1200);
  wr32(0x1054, 0x1220);
  wr16(0x1060, 0);
  wr16(0x1062, 1);

  trt_resolver rs{};
  trt_resolver_default(&rs);
  trt_image* img = nullptr;
  check(trt_map_pe(be, &rs, buf.data(), buf.size(), &img) == TRT_OK && img != nullptr,
        "fwd-ord: PE64 export-forwarder test image maps cleanly");
  if (!img) return;
  trt_images_register_alias(img, "fwd_ord_test.dll");

  void* expected = trt_resolve_export("wsock32.dll", "inet_ntoa", 0);
  void* via_find = trt_pe_find_export(be, trt_runtime_export_resolver(),
                                      img, "FwdInetNtoa", 0);
  auto proc = resolve_fn<void*(TRT_STDCALL*)(void*, const char*)>(
      "kernel32.dll", "GetProcAddress");
  void* via_gpa = proc ? proc(trt_images_handle(img), "FwdInetNtoa") : nullptr;
  check(expected && via_find == expected && via_gpa == expected,
        "fwd-ord: exported forwarder 'wsock32.#12' resolves by ordinal");
  check(trt_pe_find_export(be, trt_runtime_export_resolver(),
                           img, "BadOrdFwd", 0) == nullptr,
        "fwd-ord: zero-ordinal forwarder 'wsock32.#0' is rejected");
}

static void test_unsorted_export_names(const trt_backend* be) {
  // Gravity Circuit (run394): luaJIT_BC_* probes against the fused LOVE
  // exe all missed. Export name tables from fused/toolchain-generated
  // images are not always strcmp-sorted; find_export must still resolve
  // every present name (slash names included), and a malformed
  // AddressOfNames outside the image must fail clean, not host-AV.
  std::vector<u8> buf;
  init_minimal_pe64(buf, 0x2000);
  auto* nt = reinterpret_cast<trt_nt_headers64*>(buf.data() + 0x80);
  const u32 ed_rva = 0x1000;
  nt->optional_header.directories[TRT_PE_DIR_EXPORT] = {ed_rva, 0x200};
  auto wr32 = [&](u32 rva, u32 v) { memcpy(buf.data() + rva, &v, 4); };
  auto wr16 = [&](u32 rva, u16 v) { memcpy(buf.data() + rva, &v, 2); };
  const char* names[4] = {"luaJIT_BC_window", "luaJIT_BC_conf",
                          "luaJIT_BC_demo/demoFlags",
                          "luaJIT_BC_BUILD_INFORMATION"};
  wr32(ed_rva + 16, 1);
  wr32(ed_rva + 20, 4);
  wr32(ed_rva + 24, 4);
  wr32(ed_rva + 28, 0x1040);
  wr32(ed_rva + 32, 0x1050);
  wr32(ed_rva + 36, 0x1060);
  for (u32 i = 0; i < 4; ++i) {
    wr32(0x1040 + i * 4, 0x1300 + i * 0x10);
    const u32 name_rva = 0x1400 + i * 0x40;
    memcpy(buf.data() + name_rva, names[i], strlen(names[i]) + 1);
    wr32(0x1050 + i * 4, name_rva);
    wr16(0x1060 + i * 2, (u16)i);
  }
  trt_resolver rs{};
  trt_resolver_default(&rs);
  trt_image* img = nullptr;
  check(trt_map_pe(be, &rs, buf.data(), buf.size(), &img) == TRT_OK && img,
        "unsorted-exports: fixture maps");
  if (!img) return;
  bool all = true;
  for (u32 i = 0; i < 4; ++i) {
    void* fn = trt_pe_find_export(be, trt_runtime_export_resolver(), img,
                                  names[i], 0);
    if (fn != (void*)(img->base + 0x1300 + i * 0x10)) all = false;
  }
  check(all, "unsorted-exports: every luaJIT_BC_* name resolves despite order");
  check(trt_pe_find_export(be, trt_runtime_export_resolver(), img,
                           "luaJIT_BC_absent", 0) == nullptr,
        "unsorted-exports: absent name still misses cleanly");
  // Malformed: AddressOfNames pointing outside the image.
  wr32(ed_rva + 32, 0x7fff0000u);
  memcpy(img->base + ed_rva + 32, buf.data() + ed_rva + 32, 4);
  check(trt_pe_find_export(be, trt_runtime_export_resolver(), img,
                           "luaJIT_BC_conf", 0) == nullptr &&
            trt_pe_has_export(img, "luaJIT_BC_conf") == 0,
        "unsorted-exports: out-of-image AddressOfNames rejected, no crash");
}

static void test_unknown_handle_proc_and_ldr_logs(const trt_backend* be) {
  auto proc = resolve_fn<void*(TRT_STDCALL*)(void*, const char*)>(
      "kernel32.dll", "GetProcAddress");
  struct ansi_str { u16 len, max; u32 pad; const char* buf; };
  auto ldr = resolve_fn<u32(TRT_GUEST_ABI*)(void*, const ansi_str*, u32, void**)>(
      "ntdll.dll", "LdrGetProcedureAddress");
  check(proc && ldr, "unknown-handle logs: GetProcAddress and LdrGetProcedureAddress resolve");
  if (!proc || !ldr) return;

  std::vector<std::string> logs;
  auto has_log = [&](const char* needle) -> bool {
    for (const auto& s : logs) {
      if (s.find(needle) != std::string::npos) return true;
    }
    return false;
  };
  g_capture_logs = &logs;

  // 1) Sentinel 0x1000 -> NULL, LastError=6, logged with handle value + symbol name.
  trt_SetLastError(0);
  void* r1 = proc(reinterpret_cast<void*>(uintptr_t(0x1000)), "MissingDelayProc");
  check(r1 == nullptr && trt_GetLastError() == 6 &&
            has_log("kernel32: GetProcAddress(handle=0x1000!MissingDelayProc) -> NULL"),
        "unknown-handle: 0x1000 logs GetProcAddress(handle=0x1000!...) -> NULL and keeps LastError=6");

  // 2) NULL handle -> NULL, LastError=6, logged.
  logs.clear();
  trt_SetLastError(0);
  void* r2 = proc(nullptr, "NullHandleProc");
  check(r2 == nullptr && trt_GetLastError() == 6 &&
            has_log("kernel32: GetProcAddress(handle=0x0!NullHandleProc) -> NULL"),
        "unknown-handle: NULL logs GetProcAddress(handle=0x0!...) -> NULL and keeps LastError=6");

  // 3) Reverse-lookup helpers wired into unknown-handle logging:
  //    (a) synthetic PE header interior pointer
  logs.clear();
  u8* k32_synth = static_cast<u8*>(trt_images_synthetic_handle("kernel32.dll"));
  check(k32_synth &&
            proc(k32_synth + 16, "SynthInteriorSym") == nullptr &&
            trt_GetLastError() == 6 &&
            has_log("kernel32: GetProcAddress(kernel32.dll@0x") &&
            has_log("!SynthInteriorSym) -> NULL"),
        "unknown-handle: synthetic interior pointer names module in GetProcAddress log");

  //    (b) exported bridge implementation function pointer
  logs.clear();
  void* bridge_fn = trt_resolve_export("kernel32.dll", "GetCurrentProcessId", 0);
  check(bridge_fn &&
            proc(bridge_fn, "BridgeFnPtrSym") == nullptr &&
            trt_GetLastError() == 6 &&
            has_log("kernel32: GetProcAddress(kernel32.dll@0x") &&
            has_log("!BridgeFnPtrSym) -> NULL"),
        "unknown-handle: bridge fn pointer names module in GetProcAddress log");

  //    (c) adaptive/delay thunk code pointer
  logs.clear();
  void* thunk_pc = trt_thunk_make(be, "DELAY", "missing_thunk_mod.dll", "FakeApi");
  check(thunk_pc &&
            proc(thunk_pc, "ThunkPtrSym") == nullptr &&
            trt_GetLastError() == 6 &&
            has_log("kernel32: GetProcAddress(missing_thunk_mod.dll@0x") &&
            has_log("!ThunkPtrSym) -> NULL"),
        "unknown-handle: thunk code pointer names module in GetProcAddress log");

  //    (d) guest image interior pointer
  logs.clear();
  trt_image* guest_dll = trt_images_find("delay_loaded_guest.dll");
  check(guest_dll && guest_dll->base &&
            proc(guest_dll->base + 0x40, "GuestPcSym") == nullptr &&
            trt_GetLastError() == 6 &&
            has_log("kernel32: GetProcAddress(delay_loaded_guest.dll@0x") &&
            has_log("!GuestPcSym) -> NULL"),
        "unknown-handle: guest PC names guest DLL in GetProcAddress log");

  // 4) LdrGetProcedureAddress STATUS_DLL_NOT_FOUND (0xC0000135) logging.
  logs.clear();
  void* out = reinterpret_cast<void*>(uintptr_t(0x1234));
  const ansi_str sym{11, 12, 0, "CreateFileW"};
  check(ldr(reinterpret_cast<void*>(uintptr_t(0x1000)), &sym, 0, &out) == 0xC0000135u &&
            has_log("ntdll: LdrGetProcedureAddress(handle=0x1000!CreateFileW) -> 0xc0000135"),
        "unknown-handle: Ldr 0x1000 logs 0xc0000135 with handle and symbol");

  logs.clear();
  check(ldr(bridge_fn, &sym, 0, &out) == 0xC0000135u &&
            has_log("ntdll: LdrGetProcedureAddress(kernel32.dll@0x") &&
            has_log("!CreateFileW) -> 0xc0000135"),
        "unknown-handle: Ldr bridge fn pointer names module and 0xc0000135");

  g_capture_logs = nullptr;
}

// e127log: exit-127 + Mono 0xe0000001 diagnostic logging.
// (a) failed-GPA ring holds the last 8 misses, oldest first, evicting
// older ones; (b) the exit-diag formatter names code, caller, last API
// and the GPA tail; (c) the Mono UTF-16 sanitizer is a pure helper;
// (d) the Mono unreadable path logs on Linux (guarded reads always
// fail there, so any object pointer is unreadable -- the Win32 success
// path is verified by inspection, same as the C++ EH type naming).
static jmp_buf g_e127_exit_back;
static int g_e127_exit_code = -1;
static void e127_exit_trap(int code) {
  g_e127_exit_code = code;
  longjmp(g_e127_exit_back, 1);
}
// Noinline so the exit_caller return address lands inside this helper,
// proving the CRT exit family reports the guest caller, not the bridge.
static __attribute__((noinline)) void e127_call_exit_fn(
    void (TRT_GUEST_ABI* fn)(i32), i32 code) {
  fn(code);
}
static void test_e127_exit_diag_and_mono() {
  auto proc = resolve_fn<void*(TRT_STDCALL*)(void*, const char*)>(
      "kernel32.dll", "GetProcAddress");
  check(proc != nullptr, "e127log: GetProcAddress resolves for exit-diag test");
  if (!proc) return;

  // ---- (a) failed-GPA ring ----
  {
    std::vector<std::string> logs;
    g_capture_logs = &logs;
    check(proc(reinterpret_cast<void*>(uintptr_t(0x1000)), "E127MissingA") == nullptr,
          "e127log: unknown-handle GPA miss returns NULL");
    check(proc(reinterpret_cast<void*>(uintptr_t(0x1000)), "E127MissingB") == nullptr,
          "e127log: second unknown-handle GPA miss returns NULL");
    char tail[1024] = {};
    const int n = trt_telemetry_failed_gpa_tail(tail, (int)sizeof(tail));
    const std::string tail_s(tail);
    const size_t pos_a = tail_s.find("handle=0x1000!E127MissingA");
    const size_t pos_b = tail_s.find("handle=0x1000!E127MissingB");
    check(n >= 2 && pos_a != std::string::npos && pos_b != std::string::npos &&
              pos_a < pos_b,
          "e127log: failed-GPA tail holds misses oldest-first");
    g_capture_logs = nullptr;

    // Forty more misses evict everything older: the ring holds 32
    // (widened from 8 by the exit-127 instrumentation lane).
    for (int i = 0; i < 40; ++i) {
      char sym[32];
      snprintf(sym, sizeof(sym), "E127Cap%02d", i);
      proc(reinterpret_cast<void*>(uintptr_t(0x1000)), sym);
    }
    memset(tail, 0, sizeof(tail));
    const int n2 = trt_telemetry_failed_gpa_tail(tail, (int)sizeof(tail));
    const std::string tail2(tail);
    check(n2 == 32 && tail2.find("E127Cap07") == std::string::npos &&
              tail2.find("E127Cap08") != std::string::npos &&
              tail2.find("E127Cap39") != std::string::npos,
          "e127log: failed-GPA ring keeps the last 32 and evicts older");

    // gap_trace_begin_launch must clear stale failed-GPA entries from prior launches.
    gap_trace_begin_launch();
    memset(tail, 0, sizeof(tail));
    check(trt_telemetry_failed_gpa_tail(tail, (int)sizeof(tail)) == 0 && tail[0] == '\0',
          "e127log: gap_trace_begin_launch clears failed-GPA ring");

    // GetProcAddress(handle, nullptr) must record in failed-GPA ring.
    check(proc(nullptr, nullptr) == nullptr, "e127log: GPA(NULL, NULL) returns NULL");
    memset(tail, 0, sizeof(tail));
    check(trt_telemetry_failed_gpa_tail(tail, (int)sizeof(tail)) == 1 &&
              std::string(tail).find("!(null)") != std::string::npos,
          "e127log: GPA with NULL name recorded in failed-GPA ring");

    // UCRT common_exit() probes (AppPolicyGetProcessTerminationMethod / CorExitProcess)
    // must NOT clobber last_api with GetProcAddress.
    auto gmha = resolve_fn<void*(TRT_STDCALL*)(const char*)>("kernel32.dll", "GetModuleHandleA");
    void* hk32 = gmha ? gmha("kernel32.dll") : nullptr;
    gap_trace_begin_launch();
    gap_trace_record("CreateWindowExW");
    gap_trace_record("MessageBoxW");
    if (hk32) {
      void* app_pol = proc(hk32, "AppPolicyGetProcessTerminationMethod");
      check(app_pol != nullptr, "e127log: AppPolicyGetProcessTerminationMethod resolves");
      check(std::string(trt_telemetry_last_api()) == "MessageBoxW",
            "e127log: UCRT AppPolicyGetProcessTerminationMethod probe does not clobber last_api");
    }
    char api_tail[128] = {};
    const int an = trt_telemetry_api_tail(api_tail, (int)sizeof(api_tail));
    check(an >= 2 && std::string(api_tail).find("CreateWindowExW,MessageBoxW") != std::string::npos,
          "e127log: trt_telemetry_api_tail dumps recent APIs chronologically");

    // Tight cap must keep the NEWEST APIs rather than chopping them off.
    gap_trace_begin_launch();
    gap_trace_record("GetSystemInfo");
    gap_trace_record("GetModuleFileNameW");
    gap_trace_record("CreateWindowExW");
    gap_trace_record("MessageBoxW");
    char tight_tail[28] = {};
    const int tn = trt_telemetry_api_tail(tight_tail, (int)sizeof(tight_tail));
    check(tn == 2 && std::string(tight_tail) == "CreateWindowExW,MessageBoxW",
          "e127log: trt_telemetry_api_tail keeps newest APIs under tight cap");

    // FatalAppExitW is exported from kernel32.
    auto faew = resolve_fn<void(TRT_STDCALL*)(u32, const u16*)>("kernel32.dll", "FatalAppExitW");
    check(faew != nullptr, "e127log: FatalAppExitW exported from kernel32");
  }

  // ---- (b) exit-diag formatter ----
  {
    char line[640] = {};
    trt_exit_diag_format(line, sizeof(line), 127u, 0x140012345ull,
                         "GetProcAddress", "UnityPlayer.dll!Foo\nkernel32.dll!Bar");
    const std::string s(line);
    check(s.find("exit-diag: code=127") != std::string::npos &&
              s.find("caller=0x140012345") != std::string::npos &&
              s.find("last_api=GetProcAddress") != std::string::npos &&
              s.find("failed_gpa=UnityPlayer.dll!Foo, kernel32.dll!Bar") != std::string::npos,
          "e127log: exit-diag line names code, caller, last API, failed GPA tail");
    memset(line, 0, sizeof(line));
    trt_exit_diag_format(line, sizeof(line), 0u, 0x140000000ull, "", "");
    check(std::string(line).find("failed_gpa=(none)") != std::string::npos &&
              std::string(line).find("last_api=(none)") != std::string::npos,
          "e127log: exit-diag line reports (none) for empty API and GPA tail");
  }

  // ---- (c) Mono UTF-16 sanitizer ----
  {
    const u16 chars[] = {'S', 'y', 's', 't', 'e', 'm', '.', 'X', 0x00e9, '\n', '!'};
    char buf[64] = {};
    const size_t n = trt_mono_sanitize_utf16(chars, 11, buf, sizeof(buf));
    check(n == 11 && std::string(buf) == "System.X? !",
          "e127log: Mono UTF-16 sanitizer passes ASCII, ? for non-ASCII, space for newline");
    const u16 nul_chars[] = {'A', 0, 'B'};
    memset(buf, 0, sizeof(buf));
    check(trt_mono_sanitize_utf16(nul_chars, 3, buf, sizeof(buf)) == 1 &&
              std::string(buf) == "A",
          "e127log: Mono UTF-16 sanitizer stops at NUL");
  }

  // ---- (d) Mono unreadable path ----
  {
    std::vector<std::string> logs;
    g_capture_logs = &logs;
    const u64 args[1] = {0x1234ull};
    trt_mono_log_unhandled(args, 1);
    bool found = false;
    for (const auto& s : logs) {
      if (s.find("mono: unhandled exception (object unreadable at 0x1234)") !=
          std::string::npos)
        found = true;
    }
    check(found,
          "e127log: Mono 0xe0000001 with unreadable object logs the diagnostic line");
    g_capture_logs = nullptr;
  }

  // ---- (e) exit-127 success evidence: synth-load / stub / import /
  // exit:via entries (the empty-failure-ring cluster: guest got stubs and
  // synthesized modules, then exited internally). ----
  {
    auto ring_tail = []() {
      char buf[32 * 128] = {};
      trt_telemetry_failed_gpa_tail(buf, (int)sizeof(buf));
      return std::string(buf);
    };
    auto load_a = resolve_fn<void*(TRT_GUEST_ABI*)(const char*)>(
        "kernel32.dll", "LoadLibraryA");
    check(load_a != nullptr, "e127log: LoadLibraryA resolves for synth-load test");
    gap_trace_begin_launch();
    void* hbink = load_a ? load_a("bink2w64.dll") : nullptr;
    check(hbink && trt_images_is_synthetic(hbink),
          "e127log: LoadLibraryA(bink2w64.dll) returns synthetic handle");
    check(ring_tail().find("synth-load:bink2w64.dll") != std::string::npos,
          "e127log: synthesized LoadLibrary success recorded as synth-load:");
    check(proc(hbink, "BinkGetKeyFrame") != nullptr,
          "e127log: GPA BinkGetKeyFrame (named-silent) resolves");
    check(ring_tail().find("stub:bink2w64.dll!BinkGetKeyFrame") != std::string::npos,
          "e127log: stub-class GPA success recorded as stub:");
    check(proc(hbink, "BinkGetError") != nullptr,
          "e127log: GPA BinkGetError (real char* impl) resolves");
    check(ring_tail().find("stub:bink2w64.dll!BinkGetError") == std::string::npos,
          "e127log: real BinkGetError GPA success is not recorded as stub:");
    check(proc(hbink, "BinkOpen") != nullptr,
          "e127log: GPA BinkOpen (real impl) resolves");
    check(ring_tail().find("stub:bink2w64.dll!BinkOpen") == std::string::npos,
          "e127log: real-impl GPA success is not recorded as stub:");
    void* hk32b = load_a ? load_a("kernel32.dll") : nullptr;
    check(hk32b && proc(hk32b, "CreateFileW") != nullptr,
          "e127log: GPA kernel32 CreateFileW resolves");
    const std::string tail_e = ring_tail();
    check(tail_e.find("synth-load:kernel32.dll") != std::string::npos &&
              tail_e.find("stub:kernel32.dll!CreateFileW") == std::string::npos,
          "e127log: synth-load kernel32 recorded, real CreateFileW not stub:");

    // Static-import bind miss: minimal PE64 importing a missing module
    // symbol binds a synthesized honest-fail thunk and maps; the miss must
    // land in the ring as import:<mod>!<sym>.
    gap_trace_begin_launch();
    trt_backend be{};
    be.alloc = [](size_t bytes, u64) -> void* {
      void* q = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      return q == MAP_FAILED ? nullptr : q;
    };
    be.protect = [](void* base, size_t bytes, unsigned) -> int {
      return mprotect(base, bytes, PROT_READ | PROT_EXEC);
    };
    be.release = [](void* base, size_t bytes) {
      if (base && bytes) munmap(base, bytes);
    };
    be.log = [](const char*) {};
    std::vector<u8> pe;
    init_minimal_pe64(pe, 0x2000);
    auto* nt = reinterpret_cast<trt_nt_headers64*>(pe.data() + 0x80);
    nt->optional_header.directories[TRT_PE_DIR_IMPORT] = {
        0x1000, u32(2 * sizeof(trt_import_descriptor))};
    auto* desc = reinterpret_cast<trt_import_descriptor*>(pe.data() + 0x1000);
    memcpy(pe.data() + 0x1100, "no_such_import_xyz.dll", 23);
    memset(pe.data() + 0x1180, 0, 2);
    memcpy(pe.data() + 0x1182, "MissingStaticSym", 17);
    desc[0].original_first_thunk = 0x1140;
    desc[0].name = 0x1100;
    desc[0].first_thunk = 0x1160;
    const u64 thunk = 0x1180;
    memcpy(pe.data() + 0x1140, &thunk, 8);
    trt_resolver rs{};
    trt_resolver_default(&rs);
    trt_image* img = nullptr;
    check(trt_map_pe(&be, &rs, pe.data(), pe.size(), &img) == TRT_OK && img,
          "e127log: PE64 with missing static import maps via synthesized thunk");
    check(ring_tail().find("import:no_such_import_xyz.dll!MissingStaticSym") !=
              std::string::npos,
          "e127log: static-import bind miss recorded as import:");
    if (img) trt_unmap(&be, img);

    // exit:via + guest exit_caller for every exit API family. The boot
    // exit trap longjmps back, so each call is observable offline.
    auto run_exit = [&](const char* mod, const char* sym, i32 code,
                        const char* want_via, int want_code) {
      auto fn = resolve_fn<void (TRT_GUEST_ABI*)(i32)>(mod, sym);
      check(fn != nullptr, "e127log: exit API resolves");
      if (!fn) return;
      gap_trace_begin_launch();
      g_e127_exit_code = -1;
      trt_boot_exit_trap = &e127_exit_trap;
      if (setjmp(g_e127_exit_back) == 0) e127_call_exit_fn(fn, code);
      trt_boot_exit_trap = nullptr;
      const std::string tail = ring_tail();
      const std::string want = std::string("exit:via=") + want_via;
      check(g_e127_exit_code == want_code &&
                tail.size() >= want.size() &&
                tail.compare(tail.size() - want.size(), want.size(), want) == 0,
            "e127log: exit:via is the final ring entry naming the exit API");
      const u64 caller = trt_telemetry_exit_caller();
      const u64 helper = (u64)(uintptr_t)&e127_call_exit_fn;
      check(caller >= helper && caller < helper + 512,
            "e127log: exit_caller is the guest call site, not the bridge");
    };
    run_exit("msvcrt.dll", "exit", 127, "crt_exit", 127);
    run_exit("msvcrt.dll", "_exit", 126, "_exit", 126);
    run_exit("msvcrt.dll", "_Exit", 125, "_Exit", 125);
    run_exit("msvcrt.dll", "quick_exit", 124, "quick_exit", 124);
    run_exit("kernel32.dll", "ExitProcess", 127, "ExitProcess", 127);
    run_exit("ntdll.dll", "RtlExitUserProcess", 127, "RtlExitUserProcess", 127);
    // abort takes no code argument; drive it through the same helper
    // shape with a cast (extra arg ignored by the callee).
    run_exit("msvcrt.dll", "abort", 0, "abort", 3);

    // TerminateProcess: invalid handle is not an exit (no via entry);
    // self-terminate records exit:via=TerminateProcess.
    auto term = resolve_fn<int (TRT_STDCALL*)(void*, u32)>(
        "kernel32.dll", "TerminateProcess");
    auto cur = resolve_fn<void* (TRT_STDCALL*)()>(
        "kernel32.dll", "GetCurrentProcess");
    check(term && cur, "e127log: TerminateProcess/GetCurrentProcess resolve");
    if (term && cur) {
      gap_trace_begin_launch();
      check(term(reinterpret_cast<void*>(uintptr_t(0x1234)), 127) == 0 &&
                ring_tail().find("exit:via=") == std::string::npos,
            "e127log: invalid-handle TerminateProcess records no exit:via");
      gap_trace_begin_launch();
      g_e127_exit_code = -1;
      trt_boot_exit_trap = &e127_exit_trap;
      if (setjmp(g_e127_exit_back) == 0) term(cur(), 127);
      trt_boot_exit_trap = nullptr;
      check(g_e127_exit_code == 127 &&
                ring_tail().find("exit:via=TerminateProcess") !=
                    std::string::npos,
            "e127log: self TerminateProcess records exit:via=TerminateProcess");
    }
    gap_trace_begin_launch();
  }

  // ---- (f) gmh-fail: GetModuleHandle misses name the probed module ----
  // Baldi on 0.2.71.0: ExitProcess(127) right after GetModuleHandleW,
  // ring holding only synth-load entries. The miss must be recorded,
  // leaf-only; successes and the NULL-name form must not be.
  {
    auto ring_tail = []() {
      char buf[32 * 128] = {};
      trt_telemetry_failed_gpa_tail(buf, (int)sizeof(buf));
      return std::string(buf);
    };
    auto gmha = resolve_fn<void*(TRT_STDCALL*)(const char*)>(
        "kernel32.dll", "GetModuleHandleA");
    check(gmha != nullptr, "e127log: GetModuleHandleA resolves for gmh-fail test");
    if (gmha) {
      gap_trace_begin_launch();
      check(gmha("no_such_module_xyz.dll") == nullptr &&
                ring_tail().find("gmh-fail:no_such_module_xyz.dll") !=
                    std::string::npos,
            "e127log: GetModuleHandleA miss recorded as gmh-fail:<leaf>");
      check(gmha("C:\\games\\other_missing.dll") == nullptr &&
                ring_tail().find("gmh-fail:other_missing.dll") !=
                    std::string::npos &&
                ring_tail().find("games") == std::string::npos,
            "e127log: gmh-fail records the leaf only, no guest path");
      check(gmha("kernel32.dll") != nullptr &&
                ring_tail().find("gmh-fail:kernel32.dll") ==
                    std::string::npos,
            "e127log: GetModuleHandleA success is not recorded");
      gmha(nullptr);
      check(ring_tail().find("gmh-fail:(null)") == std::string::npos,
            "e127log: GetModuleHandleA(NULL) records no gmh-fail");
    }
    auto gmhex = resolve_fn<int(TRT_STDCALL*)(u32, const u16*, void**)>(
        "kernel32.dll", "GetModuleHandleExW");
    check(gmhex != nullptr, "e127log: GetModuleHandleExW resolves for gmh-fail test");
    if (gmhex) {
      const u16 ex_name[] = {'e', 'x', '_', 'm', 'i', 's', 's', 'i', 'n',
                             'g', '.', 'd', 'l', 'l', 0};
      void* out = reinterpret_cast<void*>(uintptr_t(0x1));
      gap_trace_begin_launch();
      check(gmhex(0, ex_name, &out) == 0 && out == nullptr &&
                ring_tail().find("gmh-fail:ex_missing.dll") !=
                    std::string::npos,
            "e127log: GetModuleHandleExW miss recorded as gmh-fail:<leaf>");
    }
    gap_trace_begin_launch();
  }
}

// Wine-port module 5 regression: msvcp140 _Cnd_* condition variables
// (PE64 bridge table + PE32 trap lane, Wine dlls/msvcp90/misc.c @ 42c95e676ec8).
struct cnd_test_thread_guard {
  std::mutex mu;
  std::condition_variable cv;
  bool done = false;
  std::thread thr;
  template <class Fn>
  explicit cnd_test_thread_guard(Fn&& fn) {
    thr = std::thread([this, f = std::forward<Fn>(fn)]() mutable {
      f();
      {
        std::lock_guard<std::mutex> lk(mu);
        done = true;
      }
      cv.notify_all();
    });
  }
  bool join_within(int timeout_ms) {
    std::unique_lock<std::mutex> lk(mu);
    const bool ok = cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                                [&] { return done; });
    lk.unlock();
    if (ok && thr.joinable()) thr.join();
    else if (!ok && thr.joinable()) thr.detach();
    return ok;
  }
};

static void test_wineport_msvcp_cnd() {
  using thread_guard = cnd_test_thread_guard;

  auto wait_until_true = [](const std::atomic<bool>& flag, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (!flag.load()) {
      if (std::chrono::steady_clock::now() >= deadline) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
  };
  auto wait_until_eq = [](const std::atomic<int>& cnt, int target, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (cnt.load() != target) {
      if (std::chrono::steady_clock::now() >= deadline) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
  };

  // ---- 1. PE64 resolution & real threading behavior (a)-(g) ----
  auto cnd_init = resolve_fn<void(TRT_GUEST_ABI*)(void*)>(
      "msvcp140.dll", "_Cnd_init_in_situ");
  auto cnd_destroy = resolve_fn<void(TRT_GUEST_ABI*)(void*)>(
      "msvcp140.dll", "_Cnd_destroy_in_situ");
  auto cnd_wait = resolve_fn<int(TRT_GUEST_ABI*)(void*, void*)>(
      "msvcp140.dll", "_Cnd_wait");
  auto cnd_timedwait = resolve_fn<int(TRT_GUEST_ABI*)(void*, void*, const void*)>(
      "msvcp140.dll", "_Cnd_timedwait");
  auto cnd_signal = resolve_fn<int(TRT_GUEST_ABI*)(void*)>(
      "msvcp140.dll", "_Cnd_signal");
  auto cnd_broadcast = resolve_fn<int(TRT_GUEST_ABI*)(void*)>(
      "msvcp140.dll", "_Cnd_broadcast");
  check(cnd_init && cnd_destroy && cnd_wait && cnd_timedwait &&
            cnd_signal && cnd_broadcast,
        "msvcp_cnd PE64 all 6 symbols resolve");
  check(resolve_fn<void*>("msvcp140_app.dll", "_Cnd_timedwait") != nullptr &&
            resolve_fn<void*>("msvcp140_app.dll", "_Cnd_init_in_situ") != nullptr,
        "msvcp_cnd PE64 msvcp140_app alias resolves");
  if (!cnd_init || !cnd_destroy || !cnd_wait || !cnd_timedwait ||
      !cnd_signal || !cnd_broadcast) {
    return;
  }

  struct pe64_cnd_mem { u64 unknown; u8 cv[72]; };
  struct pe64_mtx_mem { u64 dummy[10]; };
  struct guest_xtime { i64 sec; i32 nsec; i32 pad; };
  auto now_xtime = [](int add_ms) {
    const auto tp = std::chrono::system_clock::now() +
                    std::chrono::milliseconds(add_ms);
    const i64 ns = static_cast<i64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        tp.time_since_epoch()).count());
    guest_xtime xt{};
    xt.sec = ns / 1000000000LL;
    xt.nsec = static_cast<i32>(ns % 1000000000LL);
    if (xt.nsec < 0) {
      --xt.sec;
      xt.nsec += 1000000000;
    }
    return xt;
  };

  pe64_cnd_mem cnd{};
  pe64_mtx_mem mtx{};
  const u64 mtx_va = static_cast<u64>(reinterpret_cast<uintptr_t>(&mtx));

  // (f) signal/broadcast/wait/timedwait on uninitialized cnd return error (4), no crash, no insert
  pe64_cnd_mem uninit_cnd{};
  uninit_cnd.unknown = 0xCAFEBABE12345678ULL;
  const guest_xtime xt_uninit = now_xtime(10);
  check(cnd_signal(&uninit_cnd) == 4 && cnd_broadcast(&uninit_cnd) == 4 &&
            cnd_signal(&uninit_cnd) == 4 &&
            cnd_signal(nullptr) == 4 && cnd_broadcast(nullptr) == 4 &&
            cnd_wait(&uninit_cnd, &mtx) == 4 &&
            cnd_timedwait(&uninit_cnd, &mtx, &xt_uninit) == 4,
        "msvcp_cnd PE64 (f) uninitialized/null cnd returns _Thrd_result::_Error (4) without creating entry");
  cnd_destroy(&uninit_cnd);
  cnd_destroy(nullptr);
  check(uninit_cnd.unknown == 0xCAFEBABE12345678ULL,
        "msvcp_cnd PE64 uninitialized cnd guest memory untouched");

  cnd.unknown = 0xDEADBEEFCAFEBABEULL;
  cnd_init(&cnd);
  check(cnd.unknown == 0, "msvcp_cnd PE64 _Cnd_init_in_situ clears unknown=0");

  // (a) wait blocks until signal
  {
    std::atomic<bool> entered{false}, woke{false};
    std::atomic<int> rc{-1};
    thread_guard w([&] {
      trt_msvcp140_pe64_mtx_lock(mtx_va);
      entered.store(true);
      rc.store(cnd_wait(&cnd, &mtx));
      woke.store(true);
      trt_msvcp140_pe64_mtx_unlock(mtx_va);
    });
    const bool ready = wait_until_true(entered, 2000);
    trt_msvcp140_pe64_mtx_lock(mtx_va);
    trt_msvcp140_pe64_mtx_unlock(mtx_va);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const bool still_blocked = !woke.load();
    const int sig_rc = cnd_signal(&cnd);
    const bool joined = w.join_within(2000);
    check(ready && still_blocked && sig_rc == 0 && joined &&
              woke.load() && rc.load() == 0,
          "msvcp_cnd PE64 (a) wait blocks >=100ms until signal, then returns 0");
  }

  // (b) broadcast wakes N=3 waiters
  {
    constexpr int kN = 3;
    std::atomic<int> entered{0}, woke{0}, ok_rc{0};
    std::vector<std::unique_ptr<thread_guard>> workers;
    for (int i = 0; i < kN; ++i) {
      workers.push_back(std::make_unique<thread_guard>([&] {
        trt_msvcp140_pe64_mtx_lock(mtx_va);
        entered.fetch_add(1);
        if (cnd_wait(&cnd, &mtx) == 0) ok_rc.fetch_add(1);
        woke.fetch_add(1);
        trt_msvcp140_pe64_mtx_unlock(mtx_va);
      }));
    }
    const bool all_entered = wait_until_eq(entered, kN, 2000);
    trt_msvcp140_pe64_mtx_lock(mtx_va);
    trt_msvcp140_pe64_mtx_unlock(mtx_va);
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    const bool none_early = (woke.load() == 0);
    const int brc = cnd_broadcast(&cnd);
    bool all_joined = true;
    for (auto& wg : workers) {
      if (!wg->join_within(2000)) all_joined = false;
    }
    check(all_entered && none_early && brc == 0 && all_joined &&
              woke.load() == kN && ok_rc.load() == kN,
          "msvcp_cnd PE64 (b) broadcast wakes all 3 waiters with rc=0");
  }

  // (c) timedwait returns CND_TIMEDOUT / _Thrd_timedout (2) when unsignaled
  {
    trt_msvcp140_pe64_mtx_lock(mtx_va);
    const auto t0 = std::chrono::steady_clock::now();
    const guest_xtime xt = now_xtime(50);
    const int rc = cnd_timedwait(&cnd, &mtx, &xt);
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    const guest_xtime xt_past = now_xtime(-50);
    const int rc_past = cnd_timedwait(&cnd, &mtx, &xt_past);
    const int rc_null_xt = cnd_timedwait(&cnd, &mtx, nullptr);
    trt_msvcp140_pe64_mtx_unlock(mtx_va);
    check(rc == 2 && elapsed_ms >= 30 && elapsed_ms < 2000 &&
              rc_past == 2 && rc_null_xt == 4,
          "msvcp_cnd PE64 (c) timedwait returns _Thrd_timedout (2) after ~50ms and 4 on null xt");
  }

  // (d) timedwait returns 0 when signaled before timeout
  {
    std::atomic<bool> entered{false}, woke{false};
    std::atomic<int> rc{-1};
    thread_guard w([&] {
      trt_msvcp140_pe64_mtx_lock(mtx_va);
      entered.store(true);
      const guest_xtime xt = now_xtime(2000);
      rc.store(cnd_timedwait(&cnd, &mtx, &xt));
      woke.store(true);
      trt_msvcp140_pe64_mtx_unlock(mtx_va);
    });
    const bool ready = wait_until_true(entered, 2000);
    trt_msvcp140_pe64_mtx_lock(mtx_va);
    trt_msvcp140_pe64_mtx_unlock(mtx_va);
    const int sig_rc = cnd_signal(&cnd);
    const bool joined = w.join_within(2000);
    check(ready && sig_rc == 0 && joined && woke.load() && rc.load() == 0,
          "msvcp_cnd PE64 (d) timedwait returns 0 when signaled before timeout");
  }

  // (e) destroy_in_situ broadcasts first and wakes waiter with rc=0
  {
    std::atomic<bool> entered{false}, woke{false};
    std::atomic<int> rc{-1};
    thread_guard w([&] {
      trt_msvcp140_pe64_mtx_lock(mtx_va);
      entered.store(true);
      rc.store(cnd_wait(&cnd, &mtx));
      woke.store(true);
      trt_msvcp140_pe64_mtx_unlock(mtx_va);
    });
    const bool ready = wait_until_true(entered, 2000);
    trt_msvcp140_pe64_mtx_lock(mtx_va);
    trt_msvcp140_pe64_mtx_unlock(mtx_va);
    cnd_destroy(&cnd);
    const bool joined = w.join_within(2000);
    check(ready && joined && woke.load() && rc.load() == 0,
          "msvcp_cnd PE64 (e) destroy_in_situ wakes blocked waiter with rc=0");
  }

  // (g) post-destroy map is clean and re-init at same VA works
  {
    check(cnd_signal(&cnd) == 4 && cnd_broadcast(&cnd) == 4,
          "msvcp_cnd PE64 (g) post-destroy signal/broadcast fails cleanly (no stale entry)");
    cnd_init(&cnd);
    std::atomic<bool> entered{false}, woke{false};
    std::atomic<int> rc{-1};
    thread_guard w([&] {
      trt_msvcp140_pe64_mtx_lock(mtx_va);
      entered.store(true);
      rc.store(cnd_wait(&cnd, &mtx));
      woke.store(true);
      trt_msvcp140_pe64_mtx_unlock(mtx_va);
    });
    const bool ready = wait_until_true(entered, 2000);
    trt_msvcp140_pe64_mtx_lock(mtx_va);
    trt_msvcp140_pe64_mtx_unlock(mtx_va);
    const int sig_rc = cnd_signal(&cnd);
    const bool joined = w.join_within(2000);
    check(ready && sig_rc == 0 && joined && woke.load() && rc.load() == 0,
          "msvcp_cnd PE64 (g) re-init at same VA works");
    cnd_destroy(&cnd);
    trt_msvcp140_pe64_mtx_destroy(mtx_va);
  }

  // ---- 2. PE32 trap lane verification (a)-(g) + ABI + guest memory safety ----
  check(trt_abi_arg_count("msvcp140.dll", "_Cnd_init_in_situ") == 1 &&
            trt_abi_arg_count("msvcp140.dll", "_Cnd_destroy_in_situ") == 1 &&
            trt_abi_arg_count("msvcp140.dll", "_Cnd_wait") == 2 &&
            trt_abi_arg_count("msvcp140.dll", "_Cnd_timedwait") == 3 &&
            trt_abi_arg_count("msvcp140.dll", "_Cnd_signal") == 1 &&
            trt_abi_arg_count("msvcp140.dll", "_Cnd_broadcast") == 1 &&
            x86_is_cdecl("msvcp140.dll", "_Cnd_wait") == 1 &&
            x86_is_cdecl("msvcp140.dll", "_Cnd_timedwait") == 1,
        "msvcp_cnd PE32 ABI arg counts and cdecl convention");

  x86_context ctx{};
  check(x86_mem_commit(&ctx, 0x00010000u, 0x00090000u) == 0,
        "msvcp_cnd PE32 commit guest memory");
  const u32 cnd_va = 0x00020000u;
  const u32 mtx_32_va = 0x00020100u;
  const u32 uninit_cnd_va = 0x00020200u;
  const u32 xt_va = 0x00020300u;
  const u32 stacks[4] = {0x00040000u, 0x00050000u, 0x00060000u, 0x00070000u};

  auto call32 = [](x86_context& c, const char* sym, std::initializer_list<u32> args) -> u32 {
    u32 idx = 0;
    for (u32 a : args) {
      x86_mem_write32(&c, c.regs.esp + 4u + idx * 4u, a);
      ++idx;
    }
    int on = 0, oc = 0;
    return x86_dispatch_import(&c, -1, "msvcp140.dll", sym, &on, &oc);
  };
  auto write_xtime32 = [&](u32 va, int add_ms) {
    const auto xt = now_xtime(add_ms);
    const u64 sec_bits = static_cast<u64>(xt.sec);
    x86_mem_write32(&ctx, va + 0u, static_cast<u32>(sec_bits & 0xffffffffu));
    x86_mem_write32(&ctx, va + 4u, static_cast<u32>(sec_bits >> 32));
    x86_mem_write32(&ctx, va + 8u, static_cast<u32>(xt.nsec));
  };

  x86_context main_ctx = ctx;
  main_ctx.regs.esp = stacks[0];

  // Check _Xtime_get_ticks returns 1970-epoch 100ns ticks (not 1601 epoch)
  {
    const u32 lo = call32(main_ctx, "_Xtime_get_ticks", {});
    const u64 ticks = static_cast<u64>(lo) | (static_cast<u64>(main_ctx.regs.edx) << 32);
    const u64 sys_ticks = static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count() / 100LL);
    const u64 diff = ticks > sys_ticks ? (ticks - sys_ticks) : (sys_ticks - ticks);
    check(diff < 50000000ULL, "msvcp_cnd PE32 _Xtime_get_ticks uses 1970 Unix epoch");
  }

  call32(main_ctx, "_Mtx_init_in_situ", {mtx_32_va, 1u});
  // (f) uninitialized cnd returns 4 on PE32
  write_xtime32(xt_va, 10);
  check(call32(main_ctx, "_Cnd_signal", {uninit_cnd_va}) == 4u &&
            call32(main_ctx, "_Cnd_broadcast", {uninit_cnd_va}) == 4u &&
            call32(main_ctx, "_Cnd_wait", {uninit_cnd_va, mtx_32_va}) == 4u &&
            call32(main_ctx, "_Cnd_timedwait", {uninit_cnd_va, mtx_32_va, xt_va}) == 4u,
        "msvcp_cnd PE32 (f) uninitialized cnd returns 4");

  x86_mem_write32(&ctx, cnd_va, 0xCAFEBABEu);
  call32(main_ctx, "_Cnd_init_in_situ", {cnd_va});
  check(x86_mem_read32(&ctx, cnd_va) == 0u,
        "msvcp_cnd PE32 _Cnd_init_in_situ writes unknown=0 to guest memory");

  // (a) PE32 wait blocks until signal
  {
    std::atomic<bool> entered{false}, woke{false};
    std::atomic<u32> rc{0xffffffffu};
    thread_guard w([&] {
      x86_context tctx = ctx;
      tctx.regs.esp = stacks[1];
      call32(tctx, "_Mtx_lock", {mtx_32_va});
      entered.store(true);
      rc.store(call32(tctx, "_Cnd_wait", {cnd_va, mtx_32_va}));
      woke.store(true);
      call32(tctx, "_Mtx_unlock", {mtx_32_va});
    });
    const bool ready = wait_until_true(entered, 2000);
    call32(main_ctx, "_Mtx_lock", {mtx_32_va});
    call32(main_ctx, "_Mtx_unlock", {mtx_32_va});
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const bool still_blocked = !woke.load();
    const u32 sig_rc = call32(main_ctx, "_Cnd_signal", {cnd_va});
    const bool joined = w.join_within(2000);
    check(ready && still_blocked && sig_rc == 0u && joined &&
              woke.load() && rc.load() == 0u,
          "msvcp_cnd PE32 (a) wait blocks >=100ms until signal");
  }

  // (b) PE32 broadcast wakes 3 waiters
  {
    constexpr int kN = 3;
    std::atomic<int> entered{0}, woke{0}, ok_rc{0};
    std::vector<std::unique_ptr<thread_guard>> workers;
    for (int i = 0; i < kN; ++i) {
      workers.push_back(std::make_unique<thread_guard>([&, i] {
        x86_context tctx = ctx;
        tctx.regs.esp = stacks[i + 1];
        call32(tctx, "_Mtx_lock", {mtx_32_va});
        entered.fetch_add(1);
        if (call32(tctx, "_Cnd_wait", {cnd_va, mtx_32_va}) == 0u) ok_rc.fetch_add(1);
        woke.fetch_add(1);
        call32(tctx, "_Mtx_unlock", {mtx_32_va});
      }));
    }
    const bool all_entered = wait_until_eq(entered, kN, 2000);
    call32(main_ctx, "_Mtx_lock", {mtx_32_va});
    call32(main_ctx, "_Mtx_unlock", {mtx_32_va});
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    const bool none_early = (woke.load() == 0);
    const u32 brc = call32(main_ctx, "_Cnd_broadcast", {cnd_va});
    bool all_joined = true;
    for (auto& wg : workers) {
      if (!wg->join_within(2000)) all_joined = false;
    }
    check(all_entered && none_early && brc == 0u && all_joined &&
              woke.load() == kN && ok_rc.load() == kN,
          "msvcp_cnd PE32 (b) broadcast wakes all 3 waiters");
  }

  // (c) PE32 timedwait timeout + unmapped xt guard
  {
    call32(main_ctx, "_Mtx_lock", {mtx_32_va});
    write_xtime32(xt_va, 50);
    const auto t0 = std::chrono::steady_clock::now();
    const u32 rc = call32(main_ctx, "_Cnd_timedwait", {cnd_va, mtx_32_va, xt_va});
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    // NOTE: no in-range VA is unmapped in this lane: xg_ensure_reserved
    // commits the whole 4 GB reservation up front (demand-zeroed), so a wild
    // pointer like 0xDEAD0000 reads zeros and times out (rc 2) instead of
    // tripping the guard. The guard's operative case is the null pointer.
    const u32 rc_unmapped = call32(main_ctx, "_Cnd_timedwait", {cnd_va, mtx_32_va, 0u});
    call32(main_ctx, "_Mtx_unlock", {mtx_32_va});
    check(rc == 2u, "msvcp_cnd PE32 (c) timedwait returns 2");
    check(elapsed_ms >= 30 && elapsed_ms < 2000, "msvcp_cnd PE32 (c) timedwait elapsed >=30ms");
    check(rc_unmapped == 4u, "msvcp_cnd PE32 (c) timedwait returns 4 on null xt");
    if (rc != 2u || elapsed_ms < 30 || elapsed_ms >= 2000 || rc_unmapped != 4u) {
      fprintf(stderr, "DEBUG PE32(c): rc=%u elapsed_ms=%lld rc_unmapped=%u\n",
              rc, (long long)elapsed_ms, rc_unmapped);
    }
  }

  // (d) PE32 timedwait signaled before timeout
  {
    std::atomic<bool> entered{false}, woke{false};
    std::atomic<u32> rc{0xffffffffu};
    thread_guard w([&] {
      x86_context tctx = ctx;
      tctx.regs.esp = stacks[1];
      call32(tctx, "_Mtx_lock", {mtx_32_va});
      write_xtime32(xt_va, 2000);
      entered.store(true);
      rc.store(call32(tctx, "_Cnd_timedwait", {cnd_va, mtx_32_va, xt_va}));
      woke.store(true);
      call32(tctx, "_Mtx_unlock", {mtx_32_va});
    });
    const bool ready = wait_until_true(entered, 2000);
    call32(main_ctx, "_Mtx_lock", {mtx_32_va});
    call32(main_ctx, "_Mtx_unlock", {mtx_32_va});
    const u32 sig_rc = call32(main_ctx, "_Cnd_signal", {cnd_va});
    const bool joined = w.join_within(2000);
    check(ready && sig_rc == 0u && joined && woke.load() && rc.load() == 0u,
          "msvcp_cnd PE32 (d) timedwait returns 0 when signaled");
  }

  // (e) + (g) PE32 destroy wakes waiter + re-init at same VA
  {
    std::atomic<bool> entered{false}, woke{false};
    std::atomic<u32> rc{0xffffffffu};
    thread_guard w([&] {
      x86_context tctx = ctx;
      tctx.regs.esp = stacks[1];
      call32(tctx, "_Mtx_lock", {mtx_32_va});
      entered.store(true);
      rc.store(call32(tctx, "_Cnd_wait", {cnd_va, mtx_32_va}));
      woke.store(true);
      call32(tctx, "_Mtx_unlock", {mtx_32_va});
    });
    const bool ready = wait_until_true(entered, 2000);
    call32(main_ctx, "_Mtx_lock", {mtx_32_va});
    call32(main_ctx, "_Mtx_unlock", {mtx_32_va});
    call32(main_ctx, "_Cnd_destroy_in_situ", {cnd_va});
    const bool joined = w.join_within(2000);
    check(ready && joined && woke.load() && rc.load() == 0u,
          "msvcp_cnd PE32 (e) destroy_in_situ wakes waiter with rc=0");
    check(call32(main_ctx, "_Cnd_signal", {cnd_va}) == 4u,
          "msvcp_cnd PE32 (g) post-destroy signal fails cleanly");
    call32(main_ctx, "_Cnd_init_in_situ", {cnd_va});
    check(call32(main_ctx, "_Cnd_signal", {cnd_va}) == 0u,
          "msvcp_cnd PE32 (g) re-init at same VA works");
    call32(main_ctx, "_Cnd_destroy_in_situ", {cnd_va});
  }

  call32(main_ctx, "_Mtx_destroy_in_situ", {mtx_32_va});
  x86_mem_free(&ctx);
}

// Wine-port module 4 regression: CRT residuals — api-ms-win-crt-math-l1-1-0
// non-precise __libm_sse2_* (11), opengl32!wglSwapBuffers (1), and msvcrt
// x86 SEH pair _except_handler3 + _EH_prolog (2).
static void test_wineport_crt_residuals() {
  // ---- Part A: 11 non-precise __libm_sse2_* via api-ms-win-crt-math-l1-1-0 ----
  const char* apiset_tgt = trt_apiset_target("api-ms-win-crt-math-l1-1-0.dll");
  check(apiset_tgt && strcmp(apiset_tgt, "ucrtbase.dll") == 0,
        "crt-residuals: apiset maps api-ms-win-crt-math-l1-1-0.dll -> ucrtbase.dll");
  check(trt_module_query("api-ms-win-crt-math-l1-1-0.dll", "__libm_sse2_acos") == 1,
        "crt-residuals: module_query accepts api-ms-win-crt-math-l1-1-0.dll");

  static const char* const k_libm_11[] = {
      "__libm_sse2_acos",  "__libm_sse2_asin", "__libm_sse2_atan",
      "__libm_sse2_atan2", "__libm_sse2_cos",  "__libm_sse2_exp",
      "__libm_sse2_log",   "__libm_sse2_log10","__libm_sse2_pow",
      "__libm_sse2_sin",   "__libm_sse2_tan",
  };
  for (const char* sym : k_libm_11) {
    check(trt_abi_arg_count("api-ms-win-crt-math-l1-1-0.dll", sym) == 0 &&
              x86_is_cdecl("api-ms-win-crt-math-l1-1-0.dll", sym) == 1,
          sym);
  }
  check(trt_abi_arg_count("api-ms-win-crt-math-l1-1-0.dll", "__libm_sse2_sinf") == 0 &&
            trt_abi_arg_count("api-ms-win-crt-math-l1-1-0.dll", "__libm_sse2_powf") == 0 &&
            x86_is_cdecl("api-ms-win-crt-math-l1-1-0.dll", "__libm_sse2_sinf") == 1,
        "crt-residuals: float __libm_sse2_*f ABI");

  x86_context ctx{};
  x86_cpu_init(&ctx);
  check(x86_mem_commit(&ctx, 0x00010000u, 0x50000u) == 0,
        "crt-residuals: commit guest arena");
  ctx.seh_sentinel = 0x00010FF0u;
  x86_mem_write8(&ctx, ctx.seh_sentinel, 0xF4u);
  ctx.regs.esp = 0x0003F000u;
  ctx.regs.eip = 0xF0000010u;
  ctx.regs.fs_base = 0x00030000u;
  x86_mem_write32(&ctx, ctx.regs.fs_base, 0xFFFFFFFFu);
  ctx.running = 1;

  auto call_libm1 = [&](const char* sym, double x) -> double {
    int on = -1, oc = -1;
    memcpy(ctx.regs.xmm[0], &x, 8);
    memset(ctx.regs.xmm[1], 0, 16);
    x86_mem_write32(&ctx, ctx.regs.esp, 0x00010500u);
    x86_dispatch_import(&ctx, -1, "api-ms-win-crt-math-l1-1-0.dll", sym, &on, &oc);
    check(on == 0 && oc == 1 && ctx.running == 1 && ctx.execution == 0, sym);
    double r = 0.0;
    memcpy(&r, ctx.regs.xmm[0], 8);
    return r;
  };
  auto call_libm2 = [&](const char* sym, double a, double b) -> double {
    int on = -1, oc = -1;
    memcpy(ctx.regs.xmm[0], &a, 8);
    memcpy(ctx.regs.xmm[1], &b, 8);
    x86_mem_write32(&ctx, ctx.regs.esp, 0x00010500u);
    x86_dispatch_import(&ctx, -1, "api-ms-win-crt-math-l1-1-0.dll", sym, &on, &oc);
    check(on == 0 && oc == 1 && ctx.running == 1 && ctx.execution == 0, sym);
    double r = 0.0;
    memcpy(&r, ctx.regs.xmm[0], 8);
    return r;
  };

  check(std::fabs(call_libm1("__libm_sse2_acos", 0.5) - std::acos(0.5)) < 1e-12 &&
            std::fabs(call_libm1("__libm_sse2_acos", 1.0) - 0.0) < 1e-12,
        "__libm_sse2_acos value + edge");
  check(std::fabs(call_libm1("__libm_sse2_asin", 0.5) - std::asin(0.5)) < 1e-12 &&
            std::fabs(call_libm1("__libm_sse2_asin", 0.0) - 0.0) < 1e-12,
        "__libm_sse2_asin value + edge");
  check(std::fabs(call_libm1("__libm_sse2_atan", 1.0) - std::atan(1.0)) < 1e-12 &&
            std::fabs(call_libm1("__libm_sse2_atan", 0.0) - 0.0) < 1e-12,
        "__libm_sse2_atan value + edge");
  check(std::fabs(call_libm2("__libm_sse2_atan2", 1.0, 1.0) - std::atan2(1.0, 1.0)) < 1e-12 &&
            std::fabs(call_libm2("__libm_sse2_atan2", 0.0, -1.0) - std::atan2(0.0, -1.0)) < 1e-12,
        "__libm_sse2_atan2 value + edge");
  check(std::fabs(call_libm1("__libm_sse2_cos", 1.0) - std::cos(1.0)) < 1e-12 &&
            std::fabs(call_libm1("__libm_sse2_cos", 0.0) - 1.0) < 1e-12,
        "__libm_sse2_cos value + edge");
  check(std::fabs(call_libm1("__libm_sse2_exp", 1.5) - std::exp(1.5)) < 1e-12 &&
            std::fabs(call_libm1("__libm_sse2_exp", 0.0) - 1.0) < 1e-12,
        "__libm_sse2_exp value + edge");
  check(std::fabs(call_libm1("__libm_sse2_log", 2.5) - std::log(2.5)) < 1e-12 &&
            std::fabs(call_libm1("__libm_sse2_log", 1.0) - 0.0) < 1e-12,
        "__libm_sse2_log value + edge");
  check(std::fabs(call_libm1("__libm_sse2_log10", 100.0) - 2.0) < 1e-12 &&
            std::fabs(call_libm1("__libm_sse2_log10", 1.0) - 0.0) < 1e-12,
        "__libm_sse2_log10 value + edge");
  check(std::fabs(call_libm2("__libm_sse2_pow", 2.0, 10.0) - 1024.0) < 1e-9 &&
            std::fabs(call_libm2("__libm_sse2_pow", 5.0, 0.0) - 1.0) < 1e-12,
        "__libm_sse2_pow value + edge");
  check(std::fabs(call_libm1("__libm_sse2_sin", 1.0) - std::sin(1.0)) < 1e-12 &&
            std::fabs(call_libm1("__libm_sse2_sin", 0.0) - 0.0) < 1e-12,
        "__libm_sse2_sin value + edge");
  check(std::fabs(call_libm1("__libm_sse2_tan", 0.5) - std::tan(0.5)) < 1e-12 &&
            std::fabs(call_libm1("__libm_sse2_tan", 0.0) - 0.0) < 1e-12,
        "__libm_sse2_tan value + edge");

  // Float forms (__libm_sse2_sinf / __libm_sse2_powf)
  {
    int on = -1, oc = -1;
    float fx = 0.5f, fr = 0.0f;
    memcpy(ctx.regs.xmm[0], &fx, 4);
    x86_dispatch_import(&ctx, -1, "api-ms-win-crt-math-l1-1-0.dll",
                        "__libm_sse2_sinf", &on, &oc);
    memcpy(&fr, ctx.regs.xmm[0], 4);
    check(std::fabs(fr - ::sinf(0.5f)) < 1e-6f, "__libm_sse2_sinf float case");

    float fa = 2.0f, fb = 3.0f;
    memcpy(ctx.regs.xmm[0], &fa, 4);
    memcpy(ctx.regs.xmm[1], &fb, 4);
    x86_dispatch_import(&ctx, -1, "api-ms-win-crt-math-l1-1-0.dll",
                        "__libm_sse2_powf", &on, &oc);
    memcpy(&fr, ctx.regs.xmm[0], 4);
    check(std::fabs(fr - 8.0f) < 1e-6f, "__libm_sse2_powf float case");
  }

  // Remaining 15 api-ms-win-crt-math-l1-1-0.dll symbols: 10 _precise + 5 _CI*
  {
    const char* const mod = "api-ms-win-crt-math-l1-1-0.dll";
    static const char* const k_remaining_15[] = {
        "_libm_sse2_acos_precise",  "_libm_sse2_asin_precise",
        "_libm_sse2_atan_precise",  "_libm_sse2_cos_precise",
        "_libm_sse2_exp_precise",   "_libm_sse2_log_precise",
        "_libm_sse2_log10_precise", "_libm_sse2_sin_precise",
        "_libm_sse2_sqrt_precise",  "_libm_sse2_tan_precise",
        "_CItanh", "_CIsinh", "_CIcosh", "_CIatan2", "_CIfmod",
    };
    for (const char* sym : k_remaining_15) {
      check(trt_abi_arg_count(mod, sym) == 0 &&
                x86_is_cdecl(mod, sym) == 1 &&
                trt_module_query(mod, sym) == 1,
            sym);
    }

    check(std::fabs(call_libm1("_libm_sse2_acos_precise", 0.5) - std::acos(0.5)) < 1e-12 &&
              std::fabs(call_libm1("_libm_sse2_acos_precise", 1.0) - 0.0) < 1e-12,
          "_libm_sse2_acos_precise value + edge");
    check(std::fabs(call_libm1("_libm_sse2_asin_precise", 0.5) - std::asin(0.5)) < 1e-12 &&
              std::fabs(call_libm1("_libm_sse2_asin_precise", 0.0) - 0.0) < 1e-12,
          "_libm_sse2_asin_precise value + edge");
    check(std::fabs(call_libm1("_libm_sse2_atan_precise", 1.0) - std::atan(1.0)) < 1e-12 &&
              std::fabs(call_libm1("_libm_sse2_atan_precise", 0.0) - 0.0) < 1e-12,
          "_libm_sse2_atan_precise value + edge");
    check(std::fabs(call_libm1("_libm_sse2_cos_precise", 1.0) - std::cos(1.0)) < 1e-12 &&
              std::fabs(call_libm1("_libm_sse2_cos_precise", 0.0) - 1.0) < 1e-12,
          "_libm_sse2_cos_precise value + edge");
    check(std::fabs(call_libm1("_libm_sse2_exp_precise", 1.5) - std::exp(1.5)) < 1e-12 &&
              std::fabs(call_libm1("_libm_sse2_exp_precise", 0.0) - 1.0) < 1e-12,
          "_libm_sse2_exp_precise value + edge");
    check(std::fabs(call_libm1("_libm_sse2_log_precise", 2.5) - std::log(2.5)) < 1e-12 &&
              std::fabs(call_libm1("_libm_sse2_log_precise", 1.0) - 0.0) < 1e-12,
          "_libm_sse2_log_precise value + edge");
    check(std::fabs(call_libm1("_libm_sse2_log10_precise", 100.0) - 2.0) < 1e-12 &&
              std::fabs(call_libm1("_libm_sse2_log10_precise", 1.0) - 0.0) < 1e-12,
          "_libm_sse2_log10_precise value + edge");
    check(std::fabs(call_libm1("_libm_sse2_sin_precise", 1.0) - std::sin(1.0)) < 1e-12 &&
              std::fabs(call_libm1("_libm_sse2_sin_precise", 0.0) - 0.0) < 1e-12,
          "_libm_sse2_sin_precise value + edge");
    check(std::fabs(call_libm1("_libm_sse2_sqrt_precise", 2.0) - std::sqrt(2.0)) < 1e-12 &&
              std::fabs(call_libm1("_libm_sse2_sqrt_precise", 0.0) - 0.0) < 1e-12,
          "_libm_sse2_sqrt_precise value + edge");
    check(std::fabs(call_libm1("_libm_sse2_tan_precise", 0.5) - std::tan(0.5)) < 1e-12 &&
              std::fabs(call_libm1("_libm_sse2_tan_precise", 0.0) - 0.0) < 1e-12,
          "_libm_sse2_tan_precise value + edge");

    auto call_ci1 = [&](const char* sym, double x) -> double {
      int on = -1, oc = -1;
      ctx.regs.fpu_top = 6;
      ctx.regs.fpu[6] = x;
      ctx.regs.fpu_tags[6] = 0;
      x86_dispatch_import(&ctx, -1, mod, sym, &on, &oc);
      check((ctx.regs.fpu_top & 7) == 6 && ctx.running == 1 && ctx.execution == 0, sym);
      return ctx.regs.fpu[6];
    };
    auto call_ci2 = [&](const char* sym, double a, double b) -> double {
      int on = -1, oc = -1;
      ctx.regs.fpu_top = 6;
      ctx.regs.fpu[7] = a;
      ctx.regs.fpu[6] = b;
      ctx.regs.fpu_tags[6] = 0;
      ctx.regs.fpu_tags[7] = 0;
      x86_dispatch_import(&ctx, -1, mod, sym, &on, &oc);
      check((ctx.regs.fpu_top & 7) == 7 && ctx.running == 1 && ctx.execution == 0, sym);
      return ctx.regs.fpu[7];
    };

    check(std::fabs(call_ci1("_CItanh", 0.5) - std::tanh(0.5)) < 1e-12,
          "_CItanh(0.5) value");
    check(std::fabs(call_ci1("_CIsinh", 0.5) - std::sinh(0.5)) < 1e-12,
          "_CIsinh(0.5) value");
    check(std::fabs(call_ci1("_CIcosh", 0.0) - 1.0) < 1e-12,
          "_CIcosh(0.0) value");
    check(std::fabs(call_ci2("_CIatan2", 0.0, 1.0) - 0.0) < 1e-12,
          "_CIatan2(0.0, 1.0) value");
    check(std::fabs(call_ci2("_CIfmod", 5.5, 2.0) - 1.5) < 1e-12,
          "_CIfmod(5.5, 2.0) value");
  }

  // ---- Part B: opengl32!wglSwapBuffers ----
  {
    struct swap_obs { int count = 0; u64 last_hwnd = 0; } obs{};
    trt_gl_hooks hk{};
    hk.user = &obs;
    hk.swap_buffers = [](u64 hwnd, void* user) {
      auto* o = static_cast<swap_obs*>(user);
      ++o->count;
      o->last_hwnd = hwnd;
    };
    trt_gl_set_hooks(&hk);

    auto wgl_swap = resolve_fn<int(TRT_GUEST_ABI*)(void*)>(
        "opengl32.dll", "wglSwapBuffers");
    auto wgl_gpa = resolve_fn<void*(TRT_GUEST_ABI*)(const char*)>(
        "opengl32.dll", "wglGetProcAddress");
    check(wgl_swap != nullptr && wgl_gpa != nullptr &&
              wgl_gpa("wglSwapBuffers") == reinterpret_cast<void*>(wgl_swap),
          "wglSwapBuffers resolves in opengl32 table and wglGetProcAddress");
    if (wgl_swap) {
      const int rc64 = wgl_swap(reinterpret_cast<void*>(uintptr_t(0x1234)));
      check(rc64 == 1 && obs.count == 1 && obs.last_hwnd == 0x1234u,
            "wglSwapBuffers PE64 reaches present path and returns 1");
    }

    check(trt_abi_arg_count("opengl32.dll", "wglSwapBuffers") == 1 &&
              x86_is_cdecl("opengl32.dll", "wglSwapBuffers") == 0,
          "wglSwapBuffers PE32 1-arg stdcall ABI");
    int on = -1, oc = -1;
    // Pass a committed guest VA as HDC to prove P(0x0) keeps the handle unshifted.
    x86_mem_write32(&ctx, ctx.regs.esp, 0x00010500u);
    x86_mem_write32(&ctx, ctx.regs.esp + 4u, 0x00020000u);
    const uint32_t rc32 = x86_dispatch_import(
        &ctx, -1, "opengl32.dll", "wglSwapBuffers", &on, &oc);
    check(rc32 == 1u && on == 1 && oc == 0 && obs.count == 2 &&
              obs.last_hwnd == 0x00020000u,
          "wglSwapBuffers PE32 trap lane preserves HDC and fires present hook");

    trt_gl_set_hooks(nullptr);
  }

  // ---- OpenGL gap closure: every new/rel listed opengl32 export
  // has a generated ABI entry with the right arg count.
  static const struct { const char* sym; int argc; } k_gl_abi[] = {
      {"glColorMaterial", 2},
      {"glGetTexParameteriv", 3},
      {"glLightModelf", 2},
      {"glLightModeli", 2},
      {"glLightf", 3},
      {"glMaterialf", 3},
      {"glTexEnvfv", 3},
      {"glTexGenfv", 3},
      {"glTexGeni", 3},
      {"wglSwapBuffers", 1},
      {"wglCreateContext", 1},
      {"wglDeleteContext", 1},
      {"wglGetProcAddress", 1},
      {"wglMakeCurrent", 2},
      {"glBeginQueryARB", 2},
      {"glDebugMessageCallbackARB", 2},
      {"glDeleteObjectARB", 1},
      {"glDeleteQueriesARB", 2},
      {"glEndQueryARB", 1},
      {"glGenQueriesARB", 2},
      {"glGetFramebufferAttachmentParameteriv", 4},
      {"glGetFramebufferAttachmentParameterivEXT", 4},
      {"glGetInfoLogARB", 4},
      {"glGetObjectParameterivARB", 3},
      {"glGetQueryObjecti64v", 3},
      {"glGetQueryObjecti64vARB", 3},
      {"glGetQueryObjectivARB", 3},
      {"glGetQueryObjectui64v", 3},
      {"glGetQueryObjectui64vARB", 3},
      {"glGetQueryObjectui64vEXT", 3},
      {"glGetQueryObjectuivARB", 3},
      {"glRectd", 4},
      {"glRectdv", 2},
      {"glRectf", 4},
      {"glRectfv", 2},
      {"glRecti", 4},
      {"glRectiv", 2},
      {"glRects", 4},
      {"glRectsv", 2},
      {"glTexCoord1d", 2},
      {"glTexCoord1dv", 1},
      {"glTexCoord1f", 1},
      {"glTexCoord1fv", 1},
      {"glTexCoord1i", 1},
      {"glTexCoord1iv", 1},
      {"glTexCoord1s", 1},
      {"glTexCoord1sv", 1},
      {"glTexCoord2dv", 1},
      {"glTexCoord2i", 2},
      {"glTexCoord2iv", 1},
      {"glTexCoord2s", 2},
      {"glTexCoord2sv", 1},
      {"glVertex4d", 8},
      {"glTexCoord4d", 8},
      {"glBlitFramebufferEXT", 10},
      {"glFramebufferTexture3DEXT", 6},
      {"glFramebufferTextureLayer", 5},
      {"glTexCoord3d", 6},
      {"glTexCoord3dv", 1},
      {"glTexCoord3f", 3},
      {"glTexCoord3fv", 1},
      {"glTexCoord3i", 3},
      {"glTexCoord3iv", 1},
      {"glTexCoord3s", 3},
      {"glTexCoord3sv", 1},
      {"glTexSubImage1D", 7},
      {"glVertexAttrib2sv", 2},
      {"glVertexAttrib3d", 4},
      {"glVertexAttrib3dv", 2},
      {"glVertexAttrib3fv", 2},
      {"glVertexAttrib3s", 4},
      {"glVertexAttrib3sv", 2},
      {"glVertexAttrib4Nbv", 2},
      {"glVertexAttrib4Niv", 2},
      {"glVertexAttrib4Nsv", 2},
      {"glVertexAttrib4Nub", 5},
      {"glQueryCounter", 2},
      {"glGetQueryiv", 3},
      {"glIsQuery", 1},
  };
  for (const auto& e : k_gl_abi) {
    char lbl[128];
    snprintf(lbl, sizeof(lbl), "opengl32 ABI %s argc=%d", e.sym, e.argc);
    check(trt_abi_arg_count("opengl32.dll", e.sym) == e.argc, lbl);
  }

  // ---- Part C: msvcrt x86 SEH pair (_except_handler3, _EH_prolog) ----
  check(trt_abi_arg_count("msvcrt.dll", "_except_handler3") == 4 &&
            x86_is_cdecl("msvcrt.dll", "_except_handler3") == 1,
        "_except_handler3 ABI");
  check(trt_abi_arg_count("msvcrt.dll", "_EH_prolog") == 0 &&
            x86_is_cdecl("msvcrt.dll", "_EH_prolog") == 1,
        "_EH_prolog ABI");

  {
    int on = -1, oc = -1;
    x86_mem_write32(&ctx, ctx.regs.esp, 0x00010500u);
    for (uint32_t i = 0; i < 4; ++i)
      x86_mem_write32(&ctx, ctx.regs.esp + 4u + i * 4u, 0u);
    const uint32_t eh3 = x86_dispatch_import(
        &ctx, -1, "msvcrt.dll", "_except_handler3", &on, &oc);
    check(eh3 == 1u && on == 4 && oc == 1 && ctx.running == 1 && ctx.execution == 0,
          "_except_handler3 returns ExceptionContinueSearch (1) without crashing");

    // Live FS:[0] chain walk through bound _except_handler3 trap -> next handler returns 0
    const u32 eh3_trap = trt_pe32_bind_dynamic(
        "msvcrt.dll", "_except_handler3", 0, &trt_pe32_missing_import_marker);
    check(eh3_trap != 0u, "_except_handler3 trap binds");
    const uint32_t h_cont = 0x00011200u;
    // xor eax, eax; ret (returns ExceptionContinueExecution = 0)
    const uint8_t cont_code[3] = {0x31, 0xC0, 0xC3};
    memcpy(ctx.mem.base + h_cont, cont_code, sizeof(cont_code));
    const uint32_t rec_tail = 0x00028000u;
    const uint32_t rec_head = 0x00028020u;
    x86_mem_write32(&ctx, rec_tail + 0u, 0xFFFFFFFFu);
    x86_mem_write32(&ctx, rec_tail + 4u, h_cont);
    x86_mem_write32(&ctx, rec_head + 0u, rec_tail);
    x86_mem_write32(&ctx, rec_head + 4u, eh3_trap);
    x86_mem_write32(&ctx, ctx.regs.fs_base, rec_head);
    ctx.regs.eip = 0x00010500u;
    x86_mem_write8(&ctx, 0x00010500u, 0x90u);
    check(x86_raise_seh(&ctx, 0xC0000005u, 0u, 0x00010500u, 0u, nullptr) == 0 &&
              ctx.running == 1 && ctx.execution == 0,
          "_except_handler3 declines cleanly in live FS:[0] walk");
  }

  // _EH_prolog: direct dispatch verification + live guest execution
  {
    const uint32_t ret_va = 0x00010500u;
    const uint32_t handler_va = 0x00010900u;
    const uint32_t prev_fs0 = 0x12345678u;
    const uint32_t old_ebp = 0x11112222u;
    const uint32_t esp_entry = 0x0003F000u;
    x86_mem_write8(&ctx, ret_va, 0x90u);
    x86_mem_write32(&ctx, ctx.regs.fs_base, prev_fs0);
    x86_mem_write32(&ctx, esp_entry, ret_va);
    ctx.regs.eax = handler_va;
    ctx.regs.ebp = old_ebp;
    ctx.regs.esp = esp_entry;
    ctx.regs.eip = 0xF0000010u;

    int on = -1, oc = -1;
    const uint32_t r = x86_dispatch_import(
        &ctx, -1, "msvcrt.dll", "_EH_prolog", &on, &oc);
    const uint32_t expected_frame = esp_entry - 12u;
    check(r == ret_va && on == 0 && oc == 1 &&
              ctx.running == 1 && ctx.execution == 0 &&
              ctx.regs.eip == ret_va && ctx.regs.eax == ret_va &&
              ctx.regs.ebp == esp_entry && ctx.regs.esp == expected_frame &&
              x86_mem_read32(&ctx, ctx.regs.fs_base) == expected_frame &&
              x86_mem_read32(&ctx, esp_entry - 12u) == prev_fs0 &&
              x86_mem_read32(&ctx, esp_entry - 8u) == handler_va &&
              x86_mem_read32(&ctx, esp_entry - 4u) == 0xFFFFFFFFu &&
              x86_mem_read32(&ctx, esp_entry) == old_ebp,
          "_EH_prolog builds SEH registration frame, sets EBP/ESP, links FS:[0]");

    // Live guest execution of a function calling _EH_prolog via IAT trap and
    // unlinking in its epilog.
    const u32 eh_prolog_trap = trt_pe32_bind_dynamic(
        "msvcrt.dll", "_EH_prolog", 0, &trt_pe32_missing_import_marker);
    check(eh_prolog_trap != 0u, "_EH_prolog trap binds");
    const uint32_t iat_va = 0x00029000u;
    const uint32_t obs_fs0_va = 0x00029004u;
    const uint32_t obs_prev_va = 0x00029008u;
    const uint32_t obs_hdl_va = 0x0002900Cu;
    const uint32_t obs_lvl_va = 0x00029010u;
    const uint32_t fn_va = 0x00011400u;
    x86_mem_write32(&ctx, iat_va, eh_prolog_trap);
    x86_mem_write32(&ctx, obs_fs0_va, 0u);
    x86_mem_write32(&ctx, ctx.regs.fs_base, prev_fs0);
    ctx.regs.ebp = old_ebp;
    ctx.regs.esp = 0x0003F000u;
    ctx.regs.eip = fn_va;
    ctx.running = 1;
    ctx.execution = X86_EXEC_OK;

    // Guest function machine code:
    //   mov eax, handler_va
    //   call dword ptr [iat_va]
    //   mov ecx, fs:[0]
    //   mov [obs_fs0_va], ecx
    //   mov edx, [ecx]     ; prev
    //   mov [obs_prev_va], edx
    //   mov edx, [ecx+4]   ; handler
    //   mov [obs_hdl_va], edx
    //   mov edx, [ecx+8]   ; trylevel
    //   mov [obs_lvl_va], edx
    //   mov ecx, [ebp-12]
    //   mov fs:[0], ecx
    //   mov eax, 0x42
    //   mov esp, ebp
    //   pop ebp
    //   ret
    std::vector<uint8_t> code;
    auto emit8 = [&](uint8_t b) { code.push_back(b); };
    auto emit32 = [&](uint32_t v) {
      for (int i = 0; i < 4; ++i) code.push_back((uint8_t)((v >> (i * 8)) & 0xFFu));
    };
    emit8(0xB8); emit32(handler_va);                 // mov eax, handler_va
    emit8(0xFF); emit8(0x15); emit32(iat_va);        // call [iat_va]
    emit8(0x64); emit8(0x8B); emit8(0x0D); emit32(0u); // mov ecx, fs:[0]
    emit8(0x89); emit8(0x0D); emit32(obs_fs0_va);    // mov [obs_fs0_va], ecx
    emit8(0x8B); emit8(0x11);                        // mov edx, [ecx]
    emit8(0x89); emit8(0x15); emit32(obs_prev_va);   // mov [obs_prev_va], edx
    emit8(0x8B); emit8(0x51); emit8(0x04);           // mov edx, [ecx+4]
    emit8(0x89); emit8(0x15); emit32(obs_hdl_va);    // mov [obs_hdl_va], edx
    emit8(0x8B); emit8(0x51); emit8(0x08);           // mov edx, [ecx+8]
    emit8(0x89); emit8(0x15); emit32(obs_lvl_va);    // mov [obs_lvl_va], edx
    emit8(0x8B); emit8(0x4D); emit8(0xF4);           // mov ecx, [ebp-12]
    emit8(0x64); emit8(0x89); emit8(0x0D); emit32(0u); // mov fs:[0], ecx
    emit8(0xB8); emit32(0x42u);                      // mov eax, 0x42
    emit8(0x89); emit8(0xEC);                        // mov esp, ebp
    emit8(0x5D);                                     // pop ebp
    emit8(0xC3);                                     // ret
    memcpy(ctx.mem.base + fn_va, code.data(), code.size());

    const uint32_t rc = x86_call_guest(&ctx, fn_va, nullptr, 0);
    // call_guest pushed sentinel (esp = 0x0003EFFC); call [iat] pushed ret_va (esp_entry = 0x0003EFF8);
    // frame_va = 0x0003EFF8 - 12 = 0x0003EFEC.
    const uint32_t live_frame = 0x0003EFF8u - 12u;
    check(rc == 0x42u && ctx.running == 1 && ctx.execution == 0 &&
              x86_mem_read32(&ctx, obs_fs0_va) == live_frame &&
              x86_mem_read32(&ctx, obs_prev_va) == prev_fs0 &&
              x86_mem_read32(&ctx, obs_hdl_va) == handler_va &&
              x86_mem_read32(&ctx, obs_lvl_va) == 0xFFFFFFFFu &&
              x86_mem_read32(&ctx, ctx.regs.fs_base) == prev_fs0 &&
              ctx.regs.ebp == old_ebp && ctx.regs.esp == 0x0003F000u,
          "_EH_prolog live guest execution links FS:[0] and epilog restores frame");
  }
}

static void test_undertale_msvcrt_ci() {
  // Undertale (GameMaker PE32, telemetry 2026-12-08): 14 msvcrt imports
  // bound as NAMED GAPs on 0.2.45.0 because the static import scan only
  // looks at the module table, while the PE32 trap already handles them
  // at call time (x86_handle_ci_math / _setjmp3 / operator new/delete).
  // (a) RESOLVE: all 14 resolve through the same path the loader uses.
  static const char* k_names[] = {
      "_CIexp", "_setjmp3", "_CIlog", "_CIatan", "_CIcos", "_CIasin",
      "_CIsin", "_CIatan2", "_CIacos", "_CIfmod", "_CIsqrt", "_CIpow",
      "??2@YAPAXI@Z", "??3@YAXPAX@Z",
  };
  for (const char* name : k_names)
    check(trt_resolve_module(nullptr, "msvcrt.dll", name, 0) != nullptr,
          name);
  // (b) VALUES: the registered _CI* functions compute the right answers
  // (Win64 XMM0 ABI: double in, double out).
  using ci1_fn = double (TRT_GUEST_ABI*)(double);
  using ci2_fn = double (TRT_GUEST_ABI*)(double, double);
  auto ci_exp = resolve_fn<ci1_fn>("msvcrt.dll", "_CIexp");
  auto ci_sin = resolve_fn<ci1_fn>("msvcrt.dll", "_CIsin");
  auto ci_log = resolve_fn<ci1_fn>("msvcrt.dll", "_CIlog");
  auto ci_sqrt = resolve_fn<ci1_fn>("msvcrt.dll", "_CIsqrt");
  auto ci_atan = resolve_fn<ci1_fn>("msvcrt.dll", "_CIatan");
  auto ci_cos = resolve_fn<ci1_fn>("msvcrt.dll", "_CIcos");
  auto ci_asin = resolve_fn<ci1_fn>("msvcrt.dll", "_CIasin");
  auto ci_acos = resolve_fn<ci1_fn>("msvcrt.dll", "_CIacos");
  auto ci_pow = resolve_fn<ci2_fn>("msvcrt.dll", "_CIpow");
  auto ci_atan2 = resolve_fn<ci2_fn>("msvcrt.dll", "_CIatan2");
  auto ci_fmod = resolve_fn<ci2_fn>("msvcrt.dll", "_CIfmod");
  check(ci_exp && ci_sin && ci_log && ci_sqrt && ci_atan && ci_cos &&
            ci_asin && ci_acos && ci_pow && ci_atan2 && ci_fmod,
        "undertale _CI* handlers resolve as callable functions");
  if (ci_exp && ci_sin && ci_log && ci_sqrt && ci_atan && ci_cos &&
      ci_asin && ci_acos && ci_pow && ci_atan2 && ci_fmod) {
    check(std::fabs(ci_exp(1.0) - 2.718281828459045) < 1e-12,
          "_CIexp(1) == e");
    check(ci_sin(0.0) == 0.0, "_CIsin(0) == 0");
    check(ci_log(1.0) == 0.0, "_CIlog(1) == 0");
    check(ci_sqrt(16.0) == 4.0, "_CIsqrt(16) == 4");
    check(ci_pow(2.0, 10.0) == 1024.0, "_CIpow(2,10) == 1024");
    check(std::fabs(ci_atan(1.0) - 0.7853981633974483) < 1e-12,
          "_CIatan(1) == pi/4");
    check(ci_cos(0.0) == 1.0, "_CIcos(0) == 1");
    check(ci_asin(0.0) == 0.0, "_CIasin(0) == 0");
    check(ci_acos(1.0) == 0.0, "_CIacos(1) == 0");
    check(ci_atan2(0.0, 1.0) == 0.0, "_CIatan2(0,1) == 0");
    check(ci_fmod(5.5, 2.0) == 1.5, "_CIfmod(5.5,2) == 1.5");
  }
  // (c) operator new/delete: real heap memory, writable, freed.
  using new_fn = void*(TRT_GUEST_ABI*)(u64);
  using del_fn = void(TRT_GUEST_ABI*)(void*);
  auto op_new = resolve_fn<new_fn>("msvcrt.dll", "??2@YAPAXI@Z");
  auto op_del = resolve_fn<del_fn>("msvcrt.dll", "??3@YAXPAX@Z");
  check(op_new && op_del, "undertale operator new/delete resolve");
  if (op_new && op_del) {
    void* p = op_new(64);
    check(p != nullptr, "operator new returns memory");
    if (p) {
      memset(p, 0xAB, 64);
      check(static_cast<unsigned char*>(p)[0] == 0xAB &&
                static_cast<unsigned char*>(p)[63] == 0xAB,
            "operator new memory is writable");
      op_del(p);
    }
  }
  // (d) _setjmp3 resolves with the 2-arg arity the trap table expects.
  // (Not called here: saving a host jump buffer in a test proves nothing
  // about the guest trap, which has its own handler.)
  check(trt_resolve_module(nullptr, "msvcrt.dll", "_setjmp3", 0) != nullptr &&
            trt_abi_arg_count("msvcrt.dll", "_setjmp3") == 2,
        "_setjmp3 resolves with 2 args");
}

static void test_system_parameters_info() {
  // (a) RESOLVE: all 8 Step-0 names resolve + answer exact x86 arg counts.
  const struct {
    const char* name;
    int expected_args;
  } k_step0[] = {
      {"SystemParametersInfo", 4},
      {"SystemParametersInfoW", 4},
      {"SystemParametersInfoA", 4},
      {"SystemParametersInfoForDpi", 5},
      {"_SystemParametersInfoW@16", 4},
      {"_SystemParametersInfoA@16", 4},
      {"_SystemParametersInfo@16", 4},
      {"_SystemParametersInfoForDpi@20", 5},
  };
  for (const auto& entry : k_step0) {
    void* fn = trt_resolve_module(nullptr, "user32.dll", entry.name, 0);
    const int argc = trt_abi_arg_count("user32.dll", entry.name);
    const int cdecl_flag = x86_is_cdecl("user32.dll", entry.name);
    check(fn != nullptr && argc == entry.expected_args && cdecl_flag == 0,
          entry.name);
  }
  // Ensure brute-force wrong-arity probes (@4..@12) do NOT resolve.
  check(trt_resolve_module(nullptr, "user32.dll", "_SystemParametersInfo@4", 0) == nullptr &&
            trt_resolve_module(nullptr, "user32.dll", "_SystemParametersInfo@8", 0) == nullptr &&
            trt_resolve_module(nullptr, "user32.dll", "_SystemParametersInfoW@12", 0) == nullptr,
        "SPI rejects wrong-arity stdcall probes");

  using spi_fn = int(TRT_GUEST_ABI*)(u32, u32, void*, u32);
  using spi_dpi_fn = int(TRT_GUEST_ABI*)(u32, u32, void*, u32, u32);
  auto spiw = resolve_fn<spi_fn>("user32.dll", "SystemParametersInfoW");
  auto spia = resolve_fn<spi_fn>("user32.dll", "SystemParametersInfoA");
  auto spidpi = resolve_fn<spi_dpi_fn>("user32.dll", "SystemParametersInfoForDpi");
  auto spiw_dec = resolve_fn<spi_fn>("user32.dll", "_SystemParametersInfoW@16");
  auto spia_dec = resolve_fn<spi_fn>("user32.dll", "_SystemParametersInfoA@16");
  auto spi_plain = resolve_fn<spi_fn>("user32.dll", "SystemParametersInfo");
  auto spi_dec = resolve_fn<spi_fn>("user32.dll", "_SystemParametersInfo@16");
  auto spidpi_dec = resolve_fn<spi_dpi_fn>("user32.dll", "_SystemParametersInfoForDpi@20");
  check(spiw && spia && spidpi && spiw_dec == spiw && spia_dec == spia &&
            spi_plain == spia && spi_dec == spia && spidpi_dec == spidpi,
        "SPI decorated and plain exports map to expected handlers");
  if (!spiw || !spia || !spidpi) return;

  // (b) Every GET action writes its verified default across W and A forms.
  struct scalar_case {
    u32 get_action;
    u32 set_action;
    u32 expected;
    const char* label;
  };
  static const scalar_case k_scalars[] = {
      {0x0005, 0x0006, 1u, "SPI_GETBORDER"},
      {0x000A, 0x000B, 31u, "SPI_GETKEYBOARDSPEED"},
      {0x000E, 0x000F, 300u, "SPI_GETSCREENSAVETIMEOUT"},
      {0x0010, 0x0011, 1u, "SPI_GETSCREENSAVEACTIVE"},
      {0x0016, 0x0017, 1u, "SPI_GETKEYBOARDDELAY"},
      {0x0019, 0x001A, 1u, "SPI_GETICONTITLEWRAP"},
      {0x001B, 0x001C, 0u, "SPI_GETMENUDROPALIGNMENT"},
      {0x0026, 0x0025, 0u, "SPI_GETDRAGFULLWINDOWS"},
      {0x0044, 0x0045, 1u, "SPI_GETKEYBOARDPREF"},
      {0x0046, 0x0047, 0u, "SPI_GETSCREENREADER"},
      {0x004A, 0x004B, 1u, "SPI_GETFONTSMOOTHING"},
      {0x0062, 0x0063, 4u, "SPI_GETMOUSEHOVERWIDTH"},
      {0x0064, 0x0065, 4u, "SPI_GETMOUSEHOVERHEIGHT"},
      {0x0066, 0x0067, 400u, "SPI_GETMOUSEHOVERTIME"},
      {0x0068, 0x0069, 3u, "SPI_GETWHEELSCROLLLINES"},
      {0x006C, 0x006D, 3u, "SPI_GETWHEELSCROLLCHARS"},
      {0x006E, 0x006F, 1u, "SPI_GETSHOWIMEUI"},
      {0x0070, 0x0071, 10u, "SPI_GETMOUSESPEED"},
      {0x0072, 0x0061, 0u, "SPI_GETSCREENSAVERRUNNING"},
      {0x100A, 0x100B, 0u, "SPI_GETKEYBOARDCUES"},
      {0x1012, 0x1013, 0u, "SPI_GETMENUFADE"},
      {0x1014, 0x1015, 0u, "SPI_GETSELECTIONFADE"},
      {0x1016, 0x1017, 0u, "SPI_GETTOOLTIPANIMATION"},
      {0x101A, 0x101B, 0u, "SPI_GETCURSORSHADOW"},
      {0x101C, 0x101D, 0u, "SPI_GETMOUSESONAR"},
      {0x101E, 0x101F, 0u, "SPI_GETMOUSECLICKLOCK"},
      {0x1020, 0x1021, 0u, "SPI_GETMOUSEVANISH"},
      {0x2006, 0x2007, 1u, "SPI_GETCARETWIDTH"},
      {0x2008, 0x2009, 1200u, "SPI_GETMOUSECLICKLOCKTIME"},
      {0x200A, 0x200B, 1u, "SPI_GETFONTSMOOTHINGTYPE"},
      {0x200C, 0x200D, 0u, "SPI_GETFONTSMOOTHINGCONTRAST"},
      {0x2012, 0x2013, 1u, "SPI_GETFONTSMOOTHINGORIENTATION"},
  };
  for (const auto& sc : k_scalars) {
    u32 vw = 0xCAFEBABEu, va = 0xCAFEBABEu;
    check(spiw(sc.get_action, 0, &vw, 0) == 1 && vw == sc.expected, sc.label);
    check(spia(sc.get_action, 0, &va, 0) == 1 && va == sc.expected, sc.label);
    // (d) SET accepts with no persistent effect; subsequent GET is unchanged.
    u32 mutated = sc.expected ^ 0x5Au;
    check(spiw(sc.set_action, mutated, &mutated, 0) == 1, sc.label);
    u32 vw_after = 0xCAFEBABEu;
    check(spiw(sc.get_action, 0, &vw_after, 0) == 1 && vw_after == sc.expected,
          sc.label);
    // (e) NULL pvParam on writing GET fails safely with SetLastError(87).
    trt_SetLastError(0);
    check(spiw(sc.get_action, 0, nullptr, 0) == 0 && trt_GetLastError() == 87,
          sc.label);
  }

  // SPI_GETMOUSE (3) + SPI_SETMOUSE (4)
  {
    i32 mouse[3] = {-1, -1, -1};
    check(spiw(0x0003, 0, mouse, 0) == 1 &&
              mouse[0] == 6 && mouse[1] == 10 && mouse[2] == 1,
          "SPI_GETMOUSE W returns {6, 10, 1}");
    i32 mouse_a[3] = {-1, -1, -1};
    check(spia(0x0003, 0, mouse_a, 0) == 1 &&
              mouse_a[0] == 6 && mouse_a[1] == 10 && mouse_a[2] == 1,
          "SPI_GETMOUSE A returns {6, 10, 1}");
    i32 custom[3] = {2, 4, 0};
    check(spiw(0x0004, 0, custom, 0) == 1, "SPI_SETMOUSE returns 1");
    i32 mouse_after[3] = {-1, -1, -1};
    check(spiw(0x0003, 0, mouse_after, 0) == 1 &&
              mouse_after[0] == 6 && mouse_after[1] == 10 && mouse_after[2] == 1,
          "SPI_GETMOUSE unchanged after SPI_SETMOUSE");
    trt_SetLastError(0);
    check(spiw(0x0003, 0, nullptr, 0) == 0 && trt_GetLastError() == 87,
          "SPI_GETMOUSE rejects NULL pvParam");
  }

  // SPI_GETMINIMIZEDMETRICS (43) + SPI_SETMINIMIZEDMETRICS (44)
  {
    struct min_metrics { u32 cbSize; i32 iWidth, iHorzGap, iVertGap, iArrange; };
    min_metrics mm{};
    mm.cbSize = sizeof(mm);
    check(spiw(0x002B, sizeof(mm), &mm, 0) == 1 &&
              mm.cbSize == 20 && mm.iWidth == 154 &&
              mm.iHorzGap == 0 && mm.iVertGap == 0 && mm.iArrange == 8,
          "SPI_GETMINIMIZEDMETRICS W writes documented defaults");
    min_metrics mm_a{};
    mm_a.cbSize = sizeof(mm_a);
    check(spia(0x002B, sizeof(mm_a), &mm_a, 0) == 1 &&
              mm_a.iWidth == 154 && mm_a.iArrange == 8,
          "SPI_GETMINIMIZEDMETRICS A writes documented defaults");
    min_metrics bad_mm{};
    bad_mm.cbSize = 12;
    trt_SetLastError(0);
    check(spiw(0x002B, 12, &bad_mm, 0) == 0 && trt_GetLastError() == 87,
          "SPI_GETMINIMIZEDMETRICS rejects wrong cbSize");
    min_metrics custom_mm{sizeof(min_metrics), 200, 5, 5, 1};
    check(spiw(0x002C, sizeof(custom_mm), &custom_mm, 0) == 1,
          "SPI_SETMINIMIZEDMETRICS returns 1");
    min_metrics mm_after{sizeof(min_metrics), 0, 99, 99, 99};
    check(spiw(0x002B, 0, &mm_after, 0) == 1 &&
              mm_after.iWidth == 154 && mm_after.iHorzGap == 0 &&
              mm_after.iVertGap == 0 && mm_after.iArrange == 8,
          "SPI_GETMINIMIZEDMETRICS unchanged after SET");
    trt_SetLastError(0);
    check(spiw(0x002B, 20, nullptr, 0) == 0 && trt_GetLastError() == 87,
          "SPI_GETMINIMIZEDMETRICS rejects NULL");
  }

  // SPI_GETNONCLIENTMETRICS (41): W (504 & 500) and A (344 & 340)
  {
    u8 ncm_w_full[508];
    memset(ncm_w_full, 0xAA, sizeof(ncm_w_full));
    *reinterpret_cast<u32*>(ncm_w_full) = 504;
    check(spiw(0x0029, 504, ncm_w_full, 0) == 1 &&
              *reinterpret_cast<u32*>(ncm_w_full) == 504 &&
              *reinterpret_cast<i32*>(ncm_w_full + 4) == 1 &&
              *reinterpret_cast<i32*>(ncm_w_full + 8) == 17 &&
              *reinterpret_cast<i32*>(ncm_w_full + 16) == 19 &&
              *reinterpret_cast<i32*>(ncm_w_full + 500) == 4 &&
              ncm_w_full[504] == 0xAA,
          "SPI_GETNONCLIENTMETRICS W (504 bytes)");

    u8 ncm_w_pre[504];
    memset(ncm_w_pre, 0xAA, sizeof(ncm_w_pre));
    *reinterpret_cast<u32*>(ncm_w_pre) = 500;
    check(spiw(0x0029, 500, ncm_w_pre, 0) == 1 &&
              *reinterpret_cast<u32*>(ncm_w_pre) == 500 &&
              *reinterpret_cast<i32*>(ncm_w_pre + 4) == 1 &&
              ncm_w_pre[500] == 0xAA && ncm_w_pre[503] == 0xAA,
          "SPI_GETNONCLIENTMETRICS W (500 bytes pre-Vista)");

    u8 ncm_a_full[348];
    memset(ncm_a_full, 0xAA, sizeof(ncm_a_full));
    *reinterpret_cast<u32*>(ncm_a_full) = 344;
    check(spia(0x0029, 344, ncm_a_full, 0) == 1 &&
              *reinterpret_cast<u32*>(ncm_a_full) == 344 &&
              *reinterpret_cast<i32*>(ncm_a_full + 4) == 1 &&
              *reinterpret_cast<i32*>(ncm_a_full + 340) == 4 &&
              strcmp(reinterpret_cast<const char*>(ncm_a_full + 308), "Segoe UI") == 0 &&
              ncm_a_full[344] == 0xAA,
          "SPI_GETNONCLIENTMETRICS A (344 bytes)");

    u8 ncm_a_pre[344];
    memset(ncm_a_pre, 0xAA, sizeof(ncm_a_pre));
    *reinterpret_cast<u32*>(ncm_a_pre) = 340;
    check(spia(0x0029, 340, ncm_a_pre, 0) == 1 &&
              *reinterpret_cast<u32*>(ncm_a_pre) == 340 &&
              *reinterpret_cast<i32*>(ncm_a_pre + 4) == 1 &&
              ncm_a_pre[340] == 0xAA && ncm_a_pre[343] == 0xAA,
          "SPI_GETNONCLIENTMETRICS A (340 bytes pre-Vista)");
    trt_SetLastError(0);
    check(spiw(0x0029, 504, nullptr, 0) == 0 && trt_GetLastError() == 87 &&
              spia(0x0029, 344, nullptr, 0) == 0 && trt_GetLastError() == 87,
          "SPI_GETNONCLIENTMETRICS rejects NULL");
  }

  // SPI_GETICONMETRICS (45): W (108 bytes) and A (76 bytes)
  {
    u8 im_w[112];
    memset(im_w, 0xAA, sizeof(im_w));
    *reinterpret_cast<u32*>(im_w) = 108;
    const u16 segoe[] = {'S','e','g','o','e',' ','U','I',0};
    check(spiw(0x002D, 108, im_w, 0) == 1 &&
              *reinterpret_cast<u32*>(im_w) == 108 &&
              *reinterpret_cast<i32*>(im_w + 4) == 75 &&
              *reinterpret_cast<i32*>(im_w + 8) == 75 &&
              *reinterpret_cast<i32*>(im_w + 12) == 1 &&
              *reinterpret_cast<i32*>(im_w + 16) == -12 &&
              memcmp(im_w + 16 + 28, segoe, sizeof(segoe)) == 0 &&
              im_w[108] == 0xAA,
          "SPI_GETICONMETRICS W (108 bytes)");

    u8 im_a[80];
    memset(im_a, 0xAA, sizeof(im_a));
    *reinterpret_cast<u32*>(im_a) = 76;
    check(spia(0x002D, 76, im_a, 0) == 1 &&
              *reinterpret_cast<u32*>(im_a) == 76 &&
              *reinterpret_cast<i32*>(im_a + 4) == 75 &&
              *reinterpret_cast<i32*>(im_a + 8) == 75 &&
              *reinterpret_cast<i32*>(im_a + 12) == 1 &&
              *reinterpret_cast<i32*>(im_a + 16) == -12 &&
              strcmp(reinterpret_cast<const char*>(im_a + 16 + 28), "Segoe UI") == 0 &&
              im_a[76] == 0xAA,
          "SPI_GETICONMETRICS A (76 bytes)");
    trt_SetLastError(0);
    check(spiw(0x002D, 108, nullptr, 0) == 0 &&
              spia(0x002D, 76, nullptr, 0) == 0,
          "SPI_GETICONMETRICS rejects NULL");
  }

  // SPI_GETANIMATION (72) + SPI_SETANIMATION (73)
  {
    struct anim { u32 cbSize; i32 iMinAnimate; } a{8, 99};
    check(spiw(0x0048, 8, &a, 0) == 1 && a.cbSize == 8 && a.iMinAnimate == 0,
          "SPI_GETANIMATION W");
    a.iMinAnimate = 99;
    check(spia(0x0048, 8, &a, 0) == 1 && a.iMinAnimate == 0,
          "SPI_GETANIMATION A");
    check(spiw(0x0049, 8, &a, 0) == 1, "SPI_SETANIMATION returns 1");
    check(spiw(0x0048, 8, nullptr, 0) == 0, "SPI_GETANIMATION rejects NULL");
  }

  // SPI_GETDESKWALLPAPER (115): bounded empty string for W & A, rejects 0-len/NULL
  {
    u16 wbuf[4] = {0x1234, 0x5678, 0x9ABC, 0xDEF0};
    check(spiw(0x0073, 4, wbuf, 0) == 1 && wbuf[0] == 0 &&
              wbuf[1] == 0x5678 && wbuf[2] == 0x9ABC,
          "SPI_GETDESKWALLPAPER W writes empty NUL without overrun");
    char abuf[4] = {'X', 'Y', 'Z', 'W'};
    check(spia(0x0073, 4, abuf, 0) == 1 && abuf[0] == '\0' &&
              abuf[1] == 'Y' && abuf[2] == 'Z',
          "SPI_GETDESKWALLPAPER A writes empty NUL without overrun");
    u16 wsmall = 0xBEEF;
    char asmall = 'Q';
    trt_SetLastError(0);
    check(spiw(0x0073, 0, &wsmall, 0) == 0 && wsmall == 0xBEEF &&
              spia(0x0073, 0, &asmall, 0) == 0 && asmall == 'Q' &&
              spiw(0x0073, 4, nullptr, 0) == 0 && spia(0x0073, 4, nullptr, 0) == 0,
          "SPI_GETDESKWALLPAPER rejects 0-length or NULL buffers");
  }

  // (c) WORKAREA matches trt_display_size, SET has no persistent effect.
  {
    int prev_w = 0, prev_h = 0;
    trt_display_size(&prev_w, &prev_h);
    trt_input_display_size(1280, 720);
    int dw = 0, dh = 0;
    trt_display_size(&dw, &dh);
    i32 rc_w[4] = {-1, -1, -1, -1}, rc_a[4] = {-1, -1, -1, -1};
    check(spiw(0x0030, 0, rc_w, 0) == 1 && rc_w[0] == 0 && rc_w[1] == 0 &&
              rc_w[2] == dw && rc_w[3] == dh && dw == 1280 && dh == 720,
          "SPI_GETWORKAREA W matches trt_display_size");
    check(spia(0x0030, 0, rc_a, 0) == 1 && rc_a[0] == 0 && rc_a[1] == 0 &&
              rc_a[2] == dw && rc_a[3] == dh,
          "SPI_GETWORKAREA A matches trt_display_size");
    i32 fake_rc[4] = {10, 20, 300, 400};
    check(spiw(0x002F, 0, fake_rc, 0) == 1, "SPI_SETWORKAREA returns 1");
    i32 rc_after[4] = {-1, -1, -1, -1};
    check(spiw(0x0030, 0, rc_after, 0) == 1 && rc_after[0] == 0 &&
              rc_after[1] == 0 && rc_after[2] == dw && rc_after[3] == dh,
          "SPI_GETWORKAREA unchanged after SPI_SETWORKAREA");
    check(spiw(0x0030, 0, nullptr, 0) == 0, "SPI_GETWORKAREA rejects NULL");
    trt_input_display_size(prev_w, prev_h);
  }

  // (f) Unknown action returns 1 (preserved) and logs once per distinct action.
  {
    std::vector<std::string> logs;
    g_capture_logs = &logs;
    const int r1 = spiw(0x9999u, 0, nullptr, 0);
    const int r2 = spiw(0x9999u, 0, nullptr, 0);
    g_capture_logs = nullptr;
    int hits = 0;
    for (const auto& s : logs) {
      if (s.find("0x9999") != std::string::npos) ++hits;
    }
    check(r1 == 1 && r2 == 1 && hits == 1,
          "unknown SPI action returns 1 and logs once");
  }

  // (g) ForDpi (5 args) matches W form across scalar and struct actions.
  {
    int dw = 0, dh = 0;
    trt_display_size(&dw, &dh);
    i32 rc_dpi[4] = {-1, -1, -1, -1};
    check(spidpi(0x0030, 0, rc_dpi, 0, 144) == 1 && rc_dpi[0] == 0 &&
              rc_dpi[1] == 0 && rc_dpi[2] == dw && rc_dpi[3] == dh,
          "SystemParametersInfoForDpi WORKAREA matches W");
    u32 smooth = 0, speed = 0, lock_ms = 0;
    check(spidpi(0x004A, 0, &smooth, 0, 144) == 1 && smooth == 1 &&
              spidpi(0x0070, 0, &speed, 0, 144) == 1 && speed == 10 &&
              spidpi(0x2008, 0, &lock_ms, 0, 144) == 1 && lock_ms == 1200,
          "SystemParametersInfoForDpi scalar GETs match W");
    u8 ncm_dpi[504]{};
    *reinterpret_cast<u32*>(ncm_dpi) = 504;
    check(spidpi(0x0029, 504, ncm_dpi, 0, 144) == 1 &&
              *reinterpret_cast<i32*>(ncm_dpi + 4) == 1 &&
              *reinterpret_cast<i32*>(ncm_dpi + 500) == 4,
          "SystemParametersInfoForDpi NONCLIENTMETRICSW matches W");
    check(spidpi(0x004A, 0, nullptr, 0, 144) == 0,
          "SystemParametersInfoForDpi rejects NULL pvParam");
  }

  // (h) x86 trap-lane call path: pvParam (arg 2) translates from guest VA to
  // host pointer while integer args (0/1/3/4) stay untouched even when >= 0x10000.
  {
    x86_context ctx{};
    x86_cpu_init(&ctx);
    check(x86_mem_commit(&ctx, 0x00010000u, 0x40000u) == 0,
          "SPI x86 commit guest memory");
    ctx.regs.esp = 0x0003F000u;
    ctx.running = 1;
    ctx.execution = X86_EXEC_OK;

    const u32 out_va = 0x00024000u;
    const u32 ncm_va = 0x00025000u;
    const u32 wp_va = 0x00026000u;
    int nargs = -1, is_cdecl = -1;
    auto x86_call_spi = [&](int trap_idx, const char* sym,
                            std::initializer_list<u32> args) -> u32 {
      ctx.running = 1;
      ctx.execution = X86_EXEC_OK;
      u32 sp = ctx.regs.esp;
      x86_mem_write32(&ctx, sp, 0x00010500u);
      for (u32 v : args) {
        sp += 4;
        x86_mem_write32(&ctx, sp, v);
      }
      return x86_dispatch_import(&ctx, trap_idx, "user32.dll", sym, &nargs, &is_cdecl);
    };

    const u32 trap_w = trt_pe32_bind_dynamic(
        "user32.dll", "_SystemParametersInfoW@16", 0, (void*)spiw);
    const u32 trap_a = trt_pe32_bind_dynamic(
        "user32.dll", "_SystemParametersInfoA@16", 0, (void*)spia);
    const u32 trap_plain = trt_pe32_bind_dynamic(
        "user32.dll", "_SystemParametersInfo@16", 0, (void*)spi_plain);
    const u32 trap_dpi = trt_pe32_bind_dynamic(
        "user32.dll", "_SystemParametersInfoForDpi@20", 0, (void*)spidpi);
    check(trap_w && trap_a && trap_plain && trap_dpi,
          "SPI x86 dynamic traps bind");

    auto trap_idx = [](u32 tva) -> int {
      return tva >= 0xF0000000u ? (int)((tva - 0xF0000000u) / 4u) : -1;
    };

    // Pass 0x00023000u (a valid guest VA) in uiParam/fWinIni to prove arg 2
    // alone is pointer-translated, and write onto fresh zero-filled guest pages.
    x86_mem_write32(&ctx, out_va, 0xAAAAAAAAu);
    check(x86_call_spi(trap_idx(trap_w), "_SystemParametersInfoW@16",
                       {0x004Au, 0x00023000u, out_va, 0x00023000u}) == 1 &&
              nargs == 4 && is_cdecl == 0 &&
              x86_mem_read32(&ctx, out_va) == 1u,
          "x86 _SystemParametersInfoW@16 translates pvParam to guest memory");

    x86_mem_write32(&ctx, out_va, 0xAAAAAAAAu);
    check(x86_call_spi(trap_idx(trap_plain), "_SystemParametersInfo@16",
                       {0x2008u, 0u, out_va, 0u}) == 1 &&
              nargs == 4 && is_cdecl == 0 &&
              x86_mem_read32(&ctx, out_va) == 1200u,
          "x86 _SystemParametersInfo@16 writes SPI_GETMOUSECLICKLOCKTIME");

    x86_mem_write32(&ctx, ncm_va, 344u);
    check(x86_call_spi(trap_idx(trap_a), "_SystemParametersInfoA@16",
                       {0x0029u, 344u, ncm_va, 0u}) == 1 &&
              nargs == 4 && is_cdecl == 0 &&
              x86_mem_read32(&ctx, ncm_va + 4u) == 1u &&
              strcmp(reinterpret_cast<const char*>(ctx.mem.base + ncm_va + 308u),
                     "Segoe UI") == 0,
          "x86 _SystemParametersInfoA@16 writes NONCLIENTMETRICSA");

    x86_mem_write32(&ctx, wp_va, 0x12345678u);
    check(x86_call_spi(-1, "SystemParametersInfoW",
                       {0x0073u, 4u, wp_va, 0u}) == 1 &&
              nargs == 4 && is_cdecl == 0 &&
              x86_mem_read16(&ctx, wp_va) == 0u &&
              x86_mem_read16(&ctx, wp_va + 2u) == 0x1234u,
          "x86 SystemParametersInfoW writes empty DESKWALLPAPER safely");

    x86_mem_write32(&ctx, out_va, 0xAAAAAAAAu);
    check(x86_call_spi(trap_idx(trap_dpi), "_SystemParametersInfoForDpi@20",
                       {0x000Au, 0u, out_va, 0u, 144u}) == 1 &&
              nargs == 5 && is_cdecl == 0 &&
              x86_mem_read32(&ctx, out_va) == 31u,
          "x86 _SystemParametersInfoForDpi@20 pops 5 args and writes result");

    // NULL pvParam via x86 trap returns 0 without crashing.
    check(x86_call_spi(trap_idx(trap_w), "_SystemParametersInfoW@16",
                       {0x004Au, 0u, 0u, 0u}) == 0 &&
              ctx.running == 1 && ctx.execution == X86_EXEC_OK,
          "x86 SystemParametersInfo NULL pvParam returns 0 cleanly");

    x86_mem_free(&ctx);
  }
}

static void test_create_event_guest_name_translation() {
  using CreateEventA_t = void*(TRT_STDCALL*)(void*, int, int, const char*);
  using CreateEventW_t = void*(TRT_STDCALL*)(void*, int, int, const u16*);
  using OpenEventA_t = void*(TRT_STDCALL*)(u32, int, const char*);
  using CloseHandle_t = int(TRT_STDCALL*)(void*);
  auto create_a = resolve_fn<CreateEventA_t>("kernel32.dll", "CreateEventA");
  auto create_w = resolve_fn<CreateEventW_t>("kernel32.dll", "CreateEventW");
  auto open_a = resolve_fn<OpenEventA_t>("kernel32.dll", "OpenEventA");
  auto close_h = resolve_fn<CloseHandle_t>("kernel32.dll", "CloseHandle");
  check(create_a && create_w && open_a && close_h,
        "CreateEventA/W and OpenEventA resolve");
  if (!create_a || !create_w || !open_a || !close_h) return;

  void* anon_direct = create_a(nullptr, 0, 0, nullptr);
  check(anon_direct != nullptr && close_h(anon_direct) != 0,
        "direct CreateEventA with null name creates anonymous event");
  check(create_a(nullptr, 0, 0, reinterpret_cast<const char*>(uintptr_t(0x1234))) == nullptr &&
            trt_GetLastError() == 87u,
        "direct CreateEventA rejects near-null bogus name pointer");
  check(create_w(nullptr, 0, 0, reinterpret_cast<const u16*>(uintptr_t(0x1234))) == nullptr &&
            trt_GetLastError() == 87u,
        "direct CreateEventW rejects near-null bogus name pointer");
  check(open_a(0x1F0003u, 0, nullptr) == nullptr && trt_GetLastError() == 87u &&
            open_a(0x1F0003u, 0, reinterpret_cast<const char*>(uintptr_t(0x1234))) == nullptr &&
            trt_GetLastError() == 87u,
        "direct OpenEventA rejects null and near-null name pointers");

  x86_context ctx{};
  x86_cpu_init(&ctx);
  if (!ctx.mem.base || x86_mem_commit(&ctx, 0x20000u, 0x2000u) != 0) {
    check(false, "reserve/commit CreateEvent PE32 fixture memory");
    x86_mem_free(&ctx);
    return;
  }
  ctx.regs.esp = 0x21800u;
  int nargs = -1, cdecl_call = -1;
  auto call_x86 = [&](const char* mod, const char* sym,
                      std::initializer_list<u32> args) -> u32 {
    ctx.running = 1;
    ctx.execution = X86_EXEC_OK;
    ctx.last_error = 0;
    u32 sp = ctx.regs.esp;
    x86_mem_write32(&ctx, sp, 0x00020500u);
    for (u32 v : args) {
      sp += 4u;
      x86_mem_write32(&ctx, sp, v);
    }
    return x86_dispatch_import(&ctx, -1, mod, sym, &nargs, &cdecl_call);
  };

  const u32 h_anon = call_x86("kernel32.dll", "CreateEventA", {0u, 0u, 0u, 0u});
  check(h_anon != 0u && nargs == 4 && cdecl_call == 0 && ctx.running == 1,
        "PE32 CreateEventA with null name creates anonymous event");
  if (h_anon) close_h(reinterpret_cast<void*>(uintptr_t(h_anon)));

  constexpr char kEventName[] = "gta-samp-worker-event";
  constexpr u32 name_a_va = 0x21000u;
  constexpr u32 name_w_va = 0x21100u;
  memcpy(ctx.mem.base + name_a_va, kEventName, sizeof(kEventName));
  for (size_t i = 0; i < sizeof(kEventName); ++i)
    x86_mem_write16(&ctx, name_w_va + (u32)(i * 2u), (u8)kEventName[i]);

  // Passing manual=1, initial=1 also verifies bit 2 (bInitialState) is not
  // mistakenly treated as a guest pointer while bit 3 (lpName) IS translated.
  const u32 h1 = call_x86("kernel32.dll", "CreateEventA", {0u, 1u, 1u, name_a_va});
  const u32 h2 = call_x86("kernel32.dll", "CreateEventW", {0u, 0u, 0u, name_w_va});
  const u32 h3 = call_x86("kernel32.dll", "OpenEventA", {0x1F0003u, 0u, name_a_va});
  check(h1 != 0u && h2 == h1 && h3 == h1 && nargs == 3 && cdecl_call == 0,
        "PE32 CreateEventA/W translate lpName and share namespace with OpenEventA");
  if (h3) close_h(reinterpret_cast<void*>(uintptr_t(h3)));
  if (h2) close_h(reinterpret_cast<void*>(uintptr_t(h2)));
  if (h1) close_h(reinterpret_cast<void*>(uintptr_t(h1)));

  // The 4 GB guest arena is committed up front (xg_ensure_reserved), so an
  // in-arena bogus pointer reads as empty memory, not as a fault: the guarantee
  // for these calls is that they return a handle instead of host-faulting
  // inside ansi_to_utf16/utf16_to_utf8 (the GTA SA-MP regression). Only a name
  // running past 32K chars without NUL, or past the 4 GB edge, is rejected.
  const u32 h_bogus = call_x86("kernel32.dll", "CreateEventA", {0u, 0u, 0u, 0xdeadbeefu});
  check(h_bogus != 0u && ctx.running == 1,
        "PE32 CreateEventA with bogus in-arena lpName creates an event instead of faulting");
  const u32 h_low = call_x86("kernel32.dll", "CreateEventA", {0u, 0u, 0u, 0x00001000u});
  check(h_low != 0u && ctx.running == 1,
        "PE32 CreateEventA with low bogus guest lpName creates an event instead of faulting");
  const u32 h_bogus_w = call_x86("kernel32.dll", "CreateEventW", {0u, 0u, 0u, 0xdeadbeefu});
  check(h_bogus_w != 0u && ctx.running == 1,
        "PE32 CreateEventW with bogus in-arena lpName creates an event instead of faulting");
  if (h_bogus) close_h(reinterpret_cast<void*>(uintptr_t(h_bogus)));
  if (h_low && h_low != h_bogus) close_h(reinterpret_cast<void*>(uintptr_t(h_low)));
  if (h_bogus_w && h_bogus_w != h_bogus && h_bogus_w != h_low)
    close_h(reinterpret_cast<void*>(uintptr_t(h_bogus_w)));

  memset(ctx.mem.base + 0x21FFCu, 'A', 4);
  const u32 h_aaaa = call_x86("kernel32.dll", "CreateEventA", {0u, 0u, 0u, 0x21FFCu});
  const u32 h_aaaa_open = call_x86("kernel32.dll", "OpenEventA", {0x1F0003u, 0u, 0x21FFCu});
  check(h_aaaa != 0u && h_aaaa_open == h_aaaa,
        "PE32 CreateEventA reads the name as stored (AAAA round-trips via OpenEventA)");
  if (h_aaaa_open) close_h(reinterpret_cast<void*>(uintptr_t(h_aaaa_open)));
  else if (h_aaaa) close_h(reinterpret_cast<void*>(uintptr_t(h_aaaa)));

  const u32 h_fwd_bogus = call_x86("api-ms-win-core-synch-l1-1-0.dll", "CreateEventA",
                                   {0u, 0u, 0u, 0xdeadbeefu});
  check(h_fwd_bogus != 0u && ctx.running == 1,
        "forwarded api-ms CreateEventA with bogus guest lpName creates an event instead of faulting");
  if (h_fwd_bogus) close_h(reinterpret_cast<void*>(uintptr_t(h_fwd_bogus)));
  const u32 h_fwd = call_x86("api-ms-win-core-synch-l1-1-0.dll", "CreateEventA",
                             {0u, 0u, 0u, name_a_va});
  check(h_fwd != 0u, "forwarded api-ms CreateEventA translates mapped guest lpName");
  if (h_fwd) close_h(reinterpret_cast<void*>(uintptr_t(h_fwd)));

  x86_mem_free(&ctx);
}

static void test_steamclient64_synthesis() {
  char dir_tmpl[] = "/tmp/trt_steamclient64_XXXXXX";
  char* tmp_dir = mkdtemp(dir_tmpl);
  check(tmp_dir != nullptr, "steamclient64 test creates temporary game directory");
  if (tmp_dir) {
    const std::string game_dir = tmp_dir;
    const std::string exe_path = game_dir + "/metro.exe";
    {
      std::vector<u8> buf(0x600, 0);
      buf[0] = 'M';
      buf[1] = 'Z';
      const u32 e_lfanew = 0x80;
      memcpy(&buf[0x3C], &e_lfanew, 4);
      buf[e_lfanew] = 'P';
      buf[e_lfanew + 1] = 'E';
      const u16 machine = TRT_PE_MACHINE_X64;
      const u16 nsec = 1;
      const u16 opt_size = 240;
      const u16 magic = TRT_PE_OPT64_MAGIC;
      memcpy(&buf[e_lfanew + 4], &machine, 2);
      memcpy(&buf[e_lfanew + 4 + 2], &nsec, 2);
      memcpy(&buf[e_lfanew + 4 + 16], &opt_size, 2);
      const size_t opt = e_lfanew + 24;
      memcpy(&buf[opt], &magic, 2);
      const size_t dirs = opt + 112;
      const u32 dir_count = 16;
      memcpy(&buf[dirs - 4], &dir_count, 4);
      const u32 imp_rva = 0x1000, imp_size = 2 * 20;
      memcpy(&buf[dirs + 8], &imp_rva, 4);
      memcpy(&buf[dirs + 12], &imp_size, 4);
      const size_t sec = opt + opt_size;
      memcpy(&buf[sec], ".idata", 6);
      const u32 vsize = 0x200, va = 0x1000, raw_size = 0x200, raw_ptr = 0x400;
      memcpy(&buf[sec + 8], &vsize, 4);
      memcpy(&buf[sec + 12], &va, 4);
      memcpy(&buf[sec + 16], &raw_size, 4);
      memcpy(&buf[sec + 20], &raw_ptr, 4);
      const u32 dll_name_rva = 0x1050;
      memcpy(&buf[0x400 + 12], &dll_name_rva, 4);
      const char dll_name[] = "steamclient64.dll";
      memcpy(&buf[0x450], dll_name, sizeof(dll_name));
      FILE* f = fopen(exe_path.c_str(), "wb");
      if (f) {
        fwrite(buf.data(), 1, buf.size(), f);
        fclose(f);
      }
    }
    if (FILE* af = fopen((game_dir + "/steam_appid.txt").c_str(), "wb")) {
      fputs("286690\n", af);
      fclose(af);
    }

    trt_engine_profile prof;
    const bool synth_ok = trt_synthesize_engine(game_dir.c_str(), "metro.exe", &prof);
    bool has_sc64_shim = false;
    for (const auto& s : prof.synthetic_shims) {
      if (s == "steamclient64.dll:bridge_steam") has_sc64_shim = true;
    }
    check(synth_ok && prof.has_steam && prof.steam_appid == 286690 && has_sc64_shim,
          "steamclient64-only import set yields has_steam=true, appid read, and steamclient64 shim");

    std::error_code ec;
    std::filesystem::remove_all(game_dir, ec);
  }

  using CreateIfaceFn = void*(TRT_GUEST_ABI*)(const char*);
  using SteamClientFn = void*(TRT_GUEST_ABI*)(void);
  auto api_client_fn = resolve_fn<SteamClientFn>("steam_api64.dll", "SteamClient");
  auto sc_create_fn = resolve_fn<CreateIfaceFn>("steamclient64.dll", "CreateInterface");
  auto sc_client_fn = resolve_fn<SteamClientFn>("steamclient64.dll", "SteamClient");
  void* api_client = api_client_fn ? api_client_fn() : nullptr;
  void* sc_iface = sc_create_fn ? sc_create_fn("SteamClient017") : nullptr;
  void* sc_client = sc_client_fn ? sc_client_fn() : nullptr;
  check(api_client != nullptr && sc_iface == api_client && sc_client == api_client,
        "steamclient64.dll CreateInterface(\"SteamClient017\") and SteamClient return the real ISteamClient");
  int cls_create = -1, cls_client = -1, cls_missing = -1;
  check(trt_symbol_class("steamclient64.dll", "CreateInterface", &cls_create) == 1 &&
            cls_create == TRT_IMPL_REAL &&
            trt_symbol_class("steamclient64.dll", "SteamClient", &cls_client) == 1 &&
            cls_client == TRT_IMPL_REAL &&
            trt_symbol_class("steamclient64.dll", "MissingExport", &cls_missing) == 1 &&
            cls_missing == TRT_IMPL_NAMED_SILENT,
        "steamclient64.dll classifies CreateInterface/SteamClient REAL and unknown exports named-silent");

  auto load_w = resolve_fn<void*(TRT_STDCALL*)(const u16*)>("kernel32.dll", "LoadLibraryW");
  auto get_proc = resolve_fn<void*(TRT_STDCALL*)(void*, const char*)>("kernel32.dll", "GetProcAddress");
  const u16 reg_path[] = {
      'C',':','\\','P','r','o','g','r','a','m',' ','F','i','l','e','s',' ','(','x','8','6',')',
      '\\','S','t','e','a','m','\\','s','t','e','a','m','c','l','i','e','n','t','6','4','.','d','l','l',0
  };
  void* sc_mod = load_w ? load_w(reg_path) : nullptr;
  auto loaded_create = (sc_mod && get_proc)
      ? reinterpret_cast<CreateIfaceFn>(get_proc(sc_mod, "CreateInterface"))
      : nullptr;
  auto loaded_client = (sc_mod && get_proc)
      ? reinterpret_cast<SteamClientFn>(get_proc(sc_mod, "SteamClient"))
      : nullptr;
  void* missing_proc = (sc_mod && get_proc) ? get_proc(sc_mod, "NonExistentSteamExport") : (void*)1;
  check(sc_mod != nullptr && trt_images_is_synthetic(sc_mod) &&
            loaded_create != nullptr && loaded_create("SteamClient017") == api_client &&
            loaded_client != nullptr && loaded_client() == api_client &&
            missing_proc == nullptr,
        "LoadLibraryW(SteamClientDll64) + GetProcAddress resolves CreateInterface/SteamClient and rejects missing exports");
}

static void test_mss64_miles_exports() {
  static const char* const k_sekiro_ail_exports[] = {
      "AIL_mem_alloc_lock_info",
      "AIL_release_sample_handle",
      "AIL_minimum_sample_buffer_size",
      "AIL_load_sample_buffer",
      "AIL_sample_user_data",
      "AIL_register_EOB_callback",
      "AIL_digital_latency",
      "AIL_mem_free_lock",
      "AIL_set_sample_user_data",
      "AIL_set_sample_playback_rate",
      "AIL_sample_buffer_available",
      "AIL_stop_sample",
      "AIL_init_sample",
      "AIL_allocate_sample_handle",
      "AIL_resume_sample",
      "AIL_set_sample_buffer_count",
      "AIL_set_sample_volume_pan",
      "AIL_set_sample_channel_levels",
      "AIL_sample_buffer_info",
  };

  for (const char* sym : k_sekiro_ail_exports) {
    char lbl[128];
    snprintf(lbl, sizeof(lbl), "resolve mss64.dll!%s", sym);
    check(trt_resolve_module(nullptr, "mss64.dll", sym, 0) != nullptr, lbl);
    int cls = -1;
    snprintf(lbl, sizeof(lbl), "mss64.dll!%s classified REAL", sym);
    check(trt_symbol_class("mss64.dll", sym, &cls) == 1 && cls == TRT_IMPL_REAL, lbl);
  }
  int startup_cls = -1;
  check(trt_symbol_class("mss64.dll", "AIL_startup", &startup_cls) == 1 &&
            startup_cls == TRT_IMPL_NAMED_SILENT,
        "mss64.dll!AIL_startup stays NAMED_SILENT");

  auto load_w = resolve_fn<void*(TRT_STDCALL*)(const u16*)>("kernel32.dll", "LoadLibraryW");
  auto get_proc = resolve_fn<void*(TRT_STDCALL*)(void*, const char*)>("kernel32.dll", "GetProcAddress");
  const u16 mss64_w[] = {'m','s','s','6','4','.','d','l','l',0};
  void* mss_mod = load_w ? load_w(mss64_w) : nullptr;
  check(mss_mod != nullptr && trt_images_is_synthetic(mss_mod),
        "LoadLibraryW(\"mss64.dll\") returns synthetic handle");
  if (!mss_mod || !get_proc) return;

  bool all_gpa = true;
  for (const char* sym : k_sekiro_ail_exports) {
    if (!get_proc(mss_mod, sym)) all_gpa = false;
  }
  check(all_gpa && get_proc(mss_mod, "AIL_nonexistent_export") == nullptr,
        "GetProcAddress resolves all 19 mss64.dll AIL_* exports and rejects missing");

  using AllocHandleFn = void*(TRT_GUEST_ABI*)(void*);
  using ReleaseHandleFn = int(TRT_GUEST_ABI*)(void*);
  using InitSampleFn = int(TRT_GUEST_ABI*)(void*, int, unsigned);
  using LatencyFn = int(TRT_GUEST_ABI*)(void*);
  using MinBufSizeFn = int(TRT_GUEST_ABI*)(void*, int, int);
  using SetBufCountFn = int(TRT_GUEST_ABI*)(void*, int);
  using SetRateFn = int(TRT_GUEST_ABI*)(void*, int);
  using SetVolPanFn = int(TRT_GUEST_ABI*)(void*, float, float);
  using SetChanLvlsFn = int(TRT_GUEST_ABI*)(void*, const float*, int);
  using SetUserDataFn = int(TRT_GUEST_ABI*)(void*, int, u64);
  using GetUserDataFn = u64(TRT_GUEST_ABI*)(void*, int);
  using MemAllocInfoFn = void*(TRT_GUEST_ABI*)(size_t, const char*, unsigned);
  using MemFreeFn = void(TRT_GUEST_ABI*)(void*);
  using BufAvailFn = int(TRT_GUEST_ABI*)(void*);
  using LoadBufFn = int(TRT_GUEST_ABI*)(void*, unsigned, const void*, unsigned);
  using BufInfoFn = int(TRT_GUEST_ABI*)(void*, int*, int*, int*, int*);
  using ResumeFn = int(TRT_GUEST_ABI*)(void*);
  using StopFn = int(TRT_GUEST_ABI*)(void*);
  using RegEobFn = int(TRT_GUEST_ABI*)(void*, void*);

  auto p_alloc = reinterpret_cast<AllocHandleFn>(get_proc(mss_mod, "AIL_allocate_sample_handle"));
  auto p_rel = reinterpret_cast<ReleaseHandleFn>(get_proc(mss_mod, "AIL_release_sample_handle"));
  auto p_init = reinterpret_cast<InitSampleFn>(get_proc(mss_mod, "AIL_init_sample"));
  auto p_lat = reinterpret_cast<LatencyFn>(get_proc(mss_mod, "AIL_digital_latency"));
  auto p_minbuf = reinterpret_cast<MinBufSizeFn>(get_proc(mss_mod, "AIL_minimum_sample_buffer_size"));
  auto p_bufcnt = reinterpret_cast<SetBufCountFn>(get_proc(mss_mod, "AIL_set_sample_buffer_count"));
  auto p_rate = reinterpret_cast<SetRateFn>(get_proc(mss_mod, "AIL_set_sample_playback_rate"));
  auto p_volpan = reinterpret_cast<SetVolPanFn>(get_proc(mss_mod, "AIL_set_sample_volume_pan"));
  auto p_chans = reinterpret_cast<SetChanLvlsFn>(get_proc(mss_mod, "AIL_set_sample_channel_levels"));
  auto p_setud = reinterpret_cast<SetUserDataFn>(get_proc(mss_mod, "AIL_set_sample_user_data"));
  auto p_getud = reinterpret_cast<GetUserDataFn>(get_proc(mss_mod, "AIL_sample_user_data"));
  auto p_malloc = reinterpret_cast<MemAllocInfoFn>(get_proc(mss_mod, "AIL_mem_alloc_lock_info"));
  auto p_mfree = reinterpret_cast<MemFreeFn>(get_proc(mss_mod, "AIL_mem_free_lock"));
  auto p_avail = reinterpret_cast<BufAvailFn>(get_proc(mss_mod, "AIL_sample_buffer_available"));
  auto p_load = reinterpret_cast<LoadBufFn>(get_proc(mss_mod, "AIL_load_sample_buffer"));
  auto p_info = reinterpret_cast<BufInfoFn>(get_proc(mss_mod, "AIL_sample_buffer_info"));
  auto p_resume = reinterpret_cast<ResumeFn>(get_proc(mss_mod, "AIL_resume_sample"));
  auto p_stop = reinterpret_cast<StopFn>(get_proc(mss_mod, "AIL_stop_sample"));
  auto p_eob = reinterpret_cast<RegEobFn>(get_proc(mss_mod, "AIL_register_EOB_callback"));

  void* sam = p_alloc(nullptr);
  check(sam != nullptr, "mss64 AIL_allocate_sample_handle returns non-null handle");
  check(p_init(sam, 3 /*DIG_F_STEREO_16*/, 0u) == 1,
        "mss64 AIL_init_sample(STEREO_16, 0) returns usable handle state");
  check(p_lat(nullptr) == 20 && p_minbuf(nullptr, 48000, 3) == 19200,
        "mss64 AIL_digital_latency and AIL_minimum_sample_buffer_size return real values");
  check(p_bufcnt(sam, 2) == 1 && p_rate(sam, 44100) == 1 &&
            p_volpan(sam, 0.8f, 0.5f) == 1,
        "mss64 sample buffer count, rate, and volume/pan succeed");

  const float levels[2] = {1.0f, 0.5f};
  check(p_chans(sam, levels, 2) == 1, "mss64 3-arg AIL_set_sample_channel_levels succeeds");

  const u64 ptr_tag = 0x0000021ac9bd1234ull;
  check(p_setud(sam, 0, ptr_tag) == 1 && p_getud(sam, 0) == ptr_tag,
        "mss64 AIL_set_sample_user_data / AIL_sample_user_data preserves full 64-bit pointer");

  void* lock_buf = p_malloc(256, "sekiro_test.cpp", 42u);
  check(lock_buf != nullptr, "mss64 AIL_mem_alloc_lock_info allocates lockable buffer");
  p_mfree(lock_buf);

  static int s_mss64_calls = 0;
  static u32 s_mss64_bytes = 0;
  static u32 s_mss64_rate = 0;
  static float s_mss64_gain = 0.0f;
  s_mss64_calls = 0;
  s_mss64_bytes = 0;
  s_mss64_rate = 0;
  s_mss64_gain = 0.0f;
  trt_audio_set_voice_hook(
      [](u64, const void*, u32 bytes, u32 rate, u32, u32, u32, float gain, void*) -> int {
        ++s_mss64_calls;
        s_mss64_bytes = bytes;
        s_mss64_rate = rate;
        s_mss64_gain = gain;
        return 0;
      },
      nullptr);

  short pcm[128];
  for (int i = 0; i < 128; ++i) pcm[i] = static_cast<short>(i * 64);
  check(p_avail(sam) == 1 && p_load(sam, 0u, pcm, sizeof(pcm)) == 1,
        "mss64 AIL_sample_buffer_available + AIL_load_sample_buffer succeeds");
  int pos = -1, len = -1, max_len = -1, pool_len = -1;
  check(p_info(sam, &pos, &len, &max_len, &pool_len) == 1 &&
            pos == 0 && len == (int)sizeof(pcm) && max_len == (int)sizeof(pcm) &&
            pool_len == 2 * (int)sizeof(pcm),
        "mss64 5-arg AIL_sample_buffer_info reports staged buffer and pool");
  check(p_resume(sam) == 1 && s_mss64_calls == 1 && s_mss64_bytes == sizeof(pcm) &&
            s_mss64_rate == 44100 && s_mss64_gain > 0.749f && s_mss64_gain < 0.751f &&
            p_avail(sam) == 1,
        "mss64 AIL_resume_sample submits buffer to mixer and frees open buffer");
  check(p_load(sam, 0u, pcm, sizeof(pcm)) == 1 && s_mss64_calls == 2 && p_avail(sam) == 1,
        "mss64 streaming AIL_load_sample_buffer submits while active");
  trt_audio_set_voice_hook(nullptr, nullptr);

  check(p_eob(sam, nullptr) == 1 && p_stop(sam) == 1 && p_rel(sam) == 1,
        "mss64 AIL_register_EOB_callback, AIL_stop_sample, AIL_release_sample_handle succeed");

  // Engine synthesizer detects mss64.dll and wires the bridge_miles shim.
  {
    const std::string game_dir = "/tmp/trt_test_mss64_synth";
    std::error_code ec;
    std::filesystem::remove_all(game_dir, ec);
    std::filesystem::create_directories(game_dir, ec);
    const std::string exe_path = game_dir + "/sekiro_probe.exe";
    std::vector<u8> buf(0x600, 0);
    buf[0] = 'M'; buf[1] = 'Z';
    const u32 pe_off = 0x80;
    memcpy(&buf[0x3c], &pe_off, 4);
    memcpy(&buf[pe_off], "PE\0\0", 4);
    const u16 machine = 0x8664;
    const u16 num_sec = 1;
    const u16 opt_sz = 0xF0;
    const u16 chars = 0x0022;
    memcpy(&buf[pe_off + 4], &machine, 2);
    memcpy(&buf[pe_off + 6], &num_sec, 2);
    memcpy(&buf[pe_off + 20], &opt_sz, 2);
    memcpy(&buf[pe_off + 22], &chars, 2);
    const u16 magic = 0x020B;
    memcpy(&buf[pe_off + 24], &magic, 2);
    const u32 sz_img = 0x2000;
    memcpy(&buf[pe_off + 24 + 56], &sz_img, 4);
    const u32 num_dd = 16;
    memcpy(&buf[pe_off + 24 + 108], &num_dd, 4);
    const u32 imp_rva = 0x1000, imp_sz = 40;
    memcpy(&buf[pe_off + 24 + 112 + 8], &imp_rva, 4);
    memcpy(&buf[pe_off + 24 + 112 + 12], &imp_sz, 4);
    const size_t sec = pe_off + 24 + opt_sz;
    memcpy(&buf[sec], ".rdata\0\0", 8);
    const u32 vsize = 0x1000, va = 0x1000, raw_size = 0x200, raw_ptr = 0x400;
    memcpy(&buf[sec + 8], &vsize, 4);
    memcpy(&buf[sec + 12], &va, 4);
    memcpy(&buf[sec + 16], &raw_size, 4);
    memcpy(&buf[sec + 20], &raw_ptr, 4);
    const u32 dll_name_rva = 0x1050;
    memcpy(&buf[0x400 + 12], &dll_name_rva, 4);
    const char dll_name[] = "mss64.dll";
    memcpy(&buf[0x450], dll_name, sizeof(dll_name));
    if (FILE* f = fopen(exe_path.c_str(), "wb")) {
      fwrite(buf.data(), 1, buf.size(), f);
      fclose(f);
    }
    trt_engine_profile prof;
    const bool synth_ok = trt_synthesize_engine(game_dir.c_str(), "sekiro_probe.exe", &prof);
    bool has_mss64_shim = false;
    for (const auto& s : prof.synthetic_shims) {
      if (s == "mss64.dll:bridge_miles") has_mss64_shim = true;
    }
    check(synth_ok && has_mss64_shim,
          "mss64.dll import adds mss64.dll:bridge_miles synthesizer shim");
    std::filesystem::remove_all(game_dir, ec);
  }
}

static std::atomic<int> g_jvm_thread_ran{0};
static u32 TRT_GUEST_ABI jvm_thread_fn(void* arg) {
  (void)arg;
  g_jvm_thread_ran.store(1);
  return 0;
}
static int g_jvm_onexit_ran = 0;
static void TRT_GUEST_ABI jvm_onexit_fn() { g_jvm_onexit_ran = 1; }

static void test_vc10_jvm_gap() {
  // Slay the Spire jvm.dll statically imports these 48 MSVCR100.dll functions
  // (telemetry guest_fault 0xc0000005 jvm.dll+0x27b1da, app 0.2.27.0). All 48
  // must resolve; the last 6 were the remaining gap.
  static const char* const k_jvm_msvcr100_imports[] = {
      "_chmod",
      "__clean_type_info_names_internal",
      "?_type_info_dtor_internal_method@type_info@@QEAAXXZ",
      "?terminate@@YAXXZ",
      "__crt_debugger_hook",
      "__CppXcptFilter",
      "_amsg_exit",
      "_encoded_null",
      "_initterm_e",
      "_timezone",
      "_initterm",
      "_malloc_crt",
      "_vsnprintf",
      "_onexit",
      "_lock",
      "__dllonexit",
      "_unlock",
      "strtoul",
      "_wassert",
      "frexp",
      "fmodf",
      "ceil",
      "_finite",
      "_beginthreadex",
      "_fstat64",
      "_get_osfhandle",
      "_lseeki64",
      "_fdopen",
      "fprintf",
      "fgetc",
      "_fileno",
      "_setmode",
      "strchr",
      "strstr",
      "strncmp",
      "strrchr",
      "memcpy",
      "sprintf",
      "strncat",
      "strncpy",
      "_purecall",
      "__C_specific_handler",
      "_strnicmp",
      "_environ",
      "log10f",
      "??3@YAXPEAX@Z",
      "memset",
      "isalnum",
  };
  const char* crt = "MSVCR100.dll";
  for (const char* sym : k_jvm_msvcr100_imports) {
    char lbl[128];
    snprintf(lbl, sizeof(lbl), "resolve MSVCR100.dll!%s", sym);
    check(trt_resolve_module(nullptr, crt, sym, 0) != nullptr, lbl);
  }
  static const char* const k_jvm_new6[] = {"memcpy", "memset", "sprintf",
                                           "_beginthreadex", "_onexit", "_purecall"};
  for (const char* sym : k_jvm_new6) {
    int cls = -1;
    char lbl[128];
    snprintf(lbl, sizeof(lbl), "MSVCR100.dll!%s classified REAL", sym);
    check(trt_symbol_class(crt, sym, &cls) == 1 && cls == TRT_IMPL_REAL, lbl);
  }

  // memcpy / memset / sprintf do real work.
  char buf[32] = {};
  char out[32] = {};
  auto copy = resolve_fn<void*(TRT_GUEST_ABI*)(void*, const void*, u64)>(crt, "memcpy");
  auto set = resolve_fn<void*(TRT_GUEST_ABI*)(void*, i32, u64)>(crt, "memset");
  auto print = resolve_fn<i32(TRT_GUEST_ABI*)(char*, const char*, ...)>(crt, "sprintf");
  check(copy && set && print, "VC10 memcpy/memset/sprintf resolve");
  if (copy && set && print) {
    check(copy(buf, "abc", 4) == buf && memcmp(buf, "abc", 4) == 0,
          "VC10 memcpy copies bytes");
    check(set(buf, 'x', 3) == buf && buf[0] == 'x' && buf[2] == 'x' && buf[3] == 0,
          "VC10 memset fills bytes");
    check(print(out, "%d-%s", 42, "jvm") == 6 && strcmp(out, "42-jvm") == 0,
          "VC10 sprintf formats");
  }

  // _beginthreadex starts a real thread (bridge CreateThread, same shape the
  // engine tests use) and _purecall resolves and returns.
  using BeginThreadExFn = u64(TRT_GUEST_ABI*)(void*, u32, void*, void*, u32, u32*);
  auto begin_ex = resolve_fn<BeginThreadExFn>(crt, "_beginthreadex");
  check(begin_ex != nullptr, "VC10 _beginthreadex resolves");
  if (begin_ex) {
    g_jvm_thread_ran.store(0);
    u32 tid = 0;
    u64 h = begin_ex(nullptr, 0, (void*)&jvm_thread_fn, nullptr, 0, &tid);
    check(h != 0 && tid != 0, "VC10 _beginthreadex starts a real thread");
    bool ran = false;
    for (int i = 0; i < 200 && !ran; ++i) {
      if (g_jvm_thread_ran.load() == 1) ran = true;
      else std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(ran, "VC10 _beginthreadex thread runs to completion");
    auto close_h = resolve_fn<i32(TRT_STDCALL*)(void*)>("kernel32.dll", "CloseHandle");
    if (close_h && h) check(close_h((void*)h) != 0, "VC10 thread handle closes");
  }
  auto pure = resolve_fn<i32(TRT_GUEST_ABI*)()>(crt, "_purecall");
  check(pure && pure() == 0, "VC10 _purecall resolves and returns");

  // _onexit registers and the handler runs at _cexit. No other test in this
  // binary registers atexit handlers, so firing the table here is safe.
  using OnexitFn = void*(TRT_GUEST_ABI*)(void*);
  auto onexit = resolve_fn<OnexitFn>(crt, "_onexit");
  check(onexit != nullptr, "VC10 _onexit resolves");
  if (onexit) {
    g_jvm_onexit_ran = 0;
    check(onexit((void*)&jvm_onexit_fn) == (void*)&jvm_onexit_fn,
          "VC10 _onexit registers and returns the function");
    auto cexit = resolve_fn<void(TRT_GUEST_ABI*)()>("msvcrt.dll", "_cexit");
    check(cexit != nullptr, "msvcrt _cexit resolves");
    if (cexit) {
      cexit();
      check(g_jvm_onexit_ran == 1, "VC10 _onexit handler runs at _cexit");
    }
  }
}

// Balatro 0.2.46.0 (love.dll + lua51.dll + SDL2): lua51.dll throws during
// startup, the C++ EH cleanup calls vcruntime140!__DestructExceptionObject,
// and because that import was missing the call went nowhere -- guest_fault
// 0xc0000005 at lua51.dll+0x55ec0, phase native_entry, 0 presents. Offline
// check: drive the registered entry point through the same resolver the
// loader uses, with a synthetic Win64 EXCEPTION_RECORD.
static int g_vcr_dtor_calls = 0;
static void* g_vcr_dtor_obj = nullptr;
static void TRT_GUEST_ABI vcr_test_dtor(void* obj) {
  ++g_vcr_dtor_calls;
  g_vcr_dtor_obj = obj;
}

// Blasphemous (issue #18): the GOG SDK (Galaxy64.dll) throws a C++
// exception (gog::RuntimeError) on a worker thread and catches it
// internally, but the vcruntime140 bridge mapped __CxxFrameHandler4 to the
// ContinueSearch stub (and did not provide __CxxFrameHandler3 at all), so
// no catch ever ran and the thread died (black screen). This test builds a
// synthetic MSVC C++ EH image (Galaxy-shaped: RuntimeError derived from
// std::exception, caught by const std::exception&) and verifies the real
// personality finds the catch, rejects a non-matching type, honours
// catch(...), and is what vcruntime140 actually resolves to.
static void test_blasphemous_cxx_frame_handler() {
  // --- the vcruntime140 table must resolve to the real personality ---
  auto fh3 = resolve_fn<void*>("vcruntime140.dll", "__CxxFrameHandler3");
  auto fh4 = resolve_fn<void*>("vcruntime140.dll", "__CxxFrameHandler4");
  check(fh3 != nullptr, "Blasphemous: vcruntime140 __CxxFrameHandler3 resolves");
  check(fh4 != nullptr, "Blasphemous: vcruntime140 __CxxFrameHandler4 resolves");
  check(fh3 == reinterpret_cast<void*>(&trt_CxxFrameHandler3),
        "Blasphemous: __CxxFrameHandler3 is the real C++ personality");
  check(fh4 == reinterpret_cast<void*>(&trt_CxxFrameHandler4),
        "Blasphemous: __CxxFrameHandler4 is the real C++ personality");

  // --- synthetic image (all RVAs relative to `img`) ---
  // Layout (offsets are RVAs):
  //   0x0000 TypeDescriptor std::exception  ".?AVexception@std@@"
  //   0x0040 TypeDescriptor gog::RuntimeError ".?AVRuntimeError@gog_1_125_1@@"
  //   0x0080 CatchableTypeArray [RuntimeError, std::exception]
  //   0x00a0 CatchableType RuntimeError
  //   0x00c0 CatchableType std::exception (base)
  //   0x0100 ThrowInfo -> CatchableTypeArray @0x0080
  //   0x0200 FuncInfo (EH3), ip_map @0x0500, try_map @0x0400, unwind @0x0300
  //   0x0300 UnwindMap (states 0..10)
  //   0x0400 TryBlockMap: [5,5] x1 catch, then sentinel
  //   0x0500 IP map: 0x1000 -> state 5, sentinel
  //   0x0600 HandlerType[1]: const std::exception&, handler @0x2000
  constexpr size_t kImgSize = 0x1000;
  u8* img = (u8*)calloc(1, kImgSize);
  check(img != nullptr, "Blasphemous: synthetic EH image allocates");
  if (!img) return;
  const u64 base = (u64)(uintptr_t)img;
  auto put32 = [&](u64 off, u32 v) { memcpy(img + off, &v, 4); };
  auto put_i32 = [&](u64 off, i32 v) { memcpy(img + off, &v, 4); };
  auto put_str = [&](u64 off, const char* s) {
    memcpy(img + off, s, strlen(s) + 1);
  };
  // TypeDescriptors: pVFTable @0 (0), spare @8 (0), name @16 (inline).
  put_str(0x0000 + 16, ".?AVexception@std@@");
  put_str(0x0040 + 16, ".?AVRuntimeError@gog_1_125_1@@");
  // CatchableTypeArray @0x0080: n=2, RVAs to the two CatchableTypes.
  put_i32(0x0080, 2);
  put32(0x0080 + 4, 0x00a0);
  put32(0x0080 + 8, 0x00c0);
  // CatchableType RuntimeError @0x00a0: props 0, type 0x0040, disp 0, size 16.
  put32(0x00a0 + 0, 0);
  put32(0x00a0 + 4, 0x0040);
  put_i32(0x00a0 + 20, 16);
  // CatchableType std::exception (base) @0x00c0: type 0x0000.
  put32(0x00c0 + 0, 0);
  put32(0x00c0 + 4, 0x0000);
  put_i32(0x00c0 + 20, 16);
  // ThrowInfo @0x0100: attributes 0, unwind 0, forward 0, cta 0x0080.
  put32(0x0100 + 12, 0x0080);
  // FuncInfo @0x0200 (EH3): magic, max_state 10, unwind 0x0300,
  // try 0x0400, ip 0x0500, unwind_help 0.
  put32(0x0200 + 0, CXX_EH_MAGIC_EH3);
  put_i32(0x0200 + 4, 10);
  put32(0x0200 + 8, 0x0300);
  put32(0x0200 + 12, 0x0400);
  put32(0x0200 + 16, 0x0500);
  // UnwindMap @0x0300: state s -> to_state s-1, action 0.
  for (int s = 0; s <= 10; ++s) {
    put_i32(0x0300 + (u64)s * 8 + 0, s - 1);
    put32(0x0300 + (u64)s * 8 + 4, 0);
  }
  // TryBlockMap @0x0400: [5,5] 1 catch @0x0600, then sentinel (try_low -1).
  put_i32(0x0400 + 0, 5);
  put_i32(0x0400 + 4, 5);
  put_i32(0x0400 + 8, 5);
  put_i32(0x0400 + 12, 1);
  put32(0x0400 + 16, 0x0600);
  put_i32(0x0400 + 20, -1);
  // IP map @0x0500: 0x1000 -> state 5, sentinel 0xFFFFFFFF.
  put32(0x0500 + 0, 0x1000);
  put_i32(0x0500 + 4, 5);
  put32(0x0500 + 8, 0xFFFFFFFFu);
  // HandlerType @0x0600: const|reference, type std::exception (0x0000),
  // disp 0x20, handler 0x2000.
  put32(0x0600 + 0, CXX_CATCH_CONST | CXX_CATCH_REFERENCE);
  put32(0x0600 + 4, 0x0000);
  put_i32(0x0600 + 8, 0x20);
  put32(0x0600 + 12, 0x2000);

  cxx_func_info fi{};
  memcpy(&fi, img + 0x0200, sizeof(fi));
  const u64 throw_info = base + 0x0100;

  // State lookup: PC 0x1000 is in state 5; PC 0x0800 is before it (-1).
  check(trt_cxx_state_for_pc(base, 0x0500, 0x1000) == 5,
        "Blasphemous: IP map gives state 5 for the throw PC");
  check(trt_cxx_state_for_pc(base, 0x0500, 0x0800) == -1,
        "Blasphemous: IP map gives -1 before the first entry");

  // Base-class catch: const std::exception& catches gog::RuntimeError.
  cxx_catch_clause clause{};
  cxx_catchable_type ct{};
  const int found = trt_cxx_find_catch(&fi, base, 5, throw_info, base,
                                       &clause, &ct);
  check(found == 1,
        "Blasphemous: const std::exception& catches gog::RuntimeError");
  check(clause.handler_rva == 0x2000,
        "Blasphemous: matched catch targets handler 0x2000");
  check(ct.type_rva == 0x0000,
        "Blasphemous: matched via the std::exception base catchable type");

  // Non-matching catch: a handler for an unrelated type must not match.
  // Rewrite the single catch's type to a fresh TypeDescriptor that is not
  // in the CatchableTypeArray.
  put_str(0x0700 + 16, ".?AVUnrelated@@");
  put32(0x0600 + 4, 0x0700);  // catch type = Unrelated TD
  const int nomatch = trt_cxx_find_catch(&fi, base, 5, throw_info, base,
                                         &clause, &ct);
  check(nomatch == 0,
        "Blasphemous: unrelated catch type does not match RuntimeError");
  put32(0x0600 + 4, 0x0000);  // restore: catch std::exception

  // catch(...): type_rva 0 matches any thrown type.
  put32(0x0600 + 4, 0);
  const int ell = trt_cxx_find_catch(&fi, base, 5, throw_info, base,
                                     &clause, &ct);
  check(ell == 1, "Blasphemous: catch(...) matches RuntimeError");
  put32(0x0600 + 4, 0x0000);  // restore

  // Wrong state: state 0 is outside the [5,5] try block, so no catch.
  const int wrong_state = trt_cxx_find_catch(&fi, base, 0, throw_info, base,
                                             &clause, &ct);
  check(wrong_state == 0,
        "Blasphemous: no catch outside the try block's state range");

  free(img);
}

// Issue #20: the __CxxFrameHandler fix (09e13d8) did not stop the
// Blasphemous Galaxy64 worker-thread death. Three gaps, each covered here:
//  (a) trt_RtlVirtualUnwind handed the personality the ADDRESS of the
//      HandlerData RVA field instead of the resolved FuncInfo address, so
//      the personality's magic check failed and it ContinueSearched every
//      frame through the Linux unwinder.
//  (b) catch matching compared type descriptors by pointer equality only,
//      so a catch whose TD is a different object for the same type
//      (cross-DLL copy) never matched.
//  (c) nothing proved the personality end-to-end. Call trt_CxxFrameHandler3
//      on a synthetic Galaxy64-style frame and verify it sets up the catch
//      object (the Linux gate's RtlUnwindEx is a no-op, so the return is
//      ContinueSearch after the transfer -- the catch-object write is the
//      proof the catch was found).
extern "C" u64 TRT_STDCALL trt_RtlVirtualUnwind(u32 handler_type,
                                                u64 image_base, u64 ctrl_pc,
                                                void* fn_entry, void* ctx,
                                                void** handler_data,
                                                u64* establisher,
                                                void* ctx_ptrs);
static void test_blasphemous_issue20_eh_dispatch() {
  // ---- (a) RtlVirtualUnwind handler_data ----
  // UnwindInfo: version 1, flags EHANDLER (0x01), prolog 0, 0 codes.
  // byte0 = 0x01 | (0x01 << 3) = 0x09. Then handler RVA 0x2000,
  // then a DWORD (0x3000). RtlVirtualUnwind returns *handler_data as the
  // INLINE address of that DWORD (tail+4): for C the scope table lives
  // there; for C++ the DWORD is an RVA the PERSONALITY resolves
  // (guest_eh.exe vs eh_probe.dll). It must NOT be image_base+RVA here.
  static u8 eh_ui[12] = {0x09, 0x00, 0x00, 0x00,
                         0x00, 0x20, 0x00, 0x00,  // handler rva 0x2000
                         0x00, 0x30, 0x00, 0x00}; // DWORD at tail+4
  static u8 eh_rf[16] = {0x00, 0x00, 0x00, 0x00,  // begin rva 0
                         0xFF, 0xFF, 0x00, 0x00,  // end rva 0xFFFF
                         0x00, 0x10, 0x00, 0x00,  // unwind rva 0x1000 -> eh_ui
                         0x00, 0x00, 0x00, 0x00};
  const u64 eh_base = (u64)(uintptr_t)eh_ui - 0x1000ull;
  static u8 eh_ctx[0x4d0];
  memset(eh_ctx, 0, sizeof(eh_ctx));
  u64 eh_rsp_slot = 0;
  *(u64*)(eh_ctx + 0x98) = (u64)(uintptr_t)&eh_rsp_slot;  // rsp
  void* eh_handler_data = (void*)0xdeadbeef;
  u64 eh_establisher = 0;
  const u64 eh_ret = trt_RtlVirtualUnwind(1u /*UNW_FLAG_EHANDLER*/, eh_base,
                                          eh_base + 0x800, eh_rf, eh_ctx,
                                          &eh_handler_data, &eh_establisher,
                                          nullptr);
  check(eh_ret == eh_base + 0x2000,
        "issue20: RtlVirtualUnwind returns the EHANDLER address");
  // tail = eh_ui+4 (0 codes), tail+4 = eh_ui+8: the inline address.
  check(eh_handler_data == (void*)((u64)(uintptr_t)eh_ui + 8),
        "issue20: RtlVirtualUnwind handler_data is the inline address (tail+4)");

  // ---- (b) + (c): synthetic image, same layout as the #18 test ----
  //   0x0000 TD std::exception ".?AVexception@std@@"
  //   0x0040 TD gog::RuntimeError ".?AVRuntimeError@gog_1_125_1@@"
  //   0x0080 CatchableTypeArray [RuntimeError, std::exception]
  //   0x00a0 CatchableType RuntimeError
  //   0x00c0 CatchableType std::exception (base)
  //   0x0100 ThrowInfo -> CatchableTypeArray @0x0080
  //   0x0200 FuncInfo (EH3), ip_map @0x0500, try_map @0x0400, unwind @0x0300
  //   0x0300 UnwindMap, 0x0400 TryBlockMap, 0x0500 IP map
  //   0x0600 HandlerType[1]: const std::exception&, handler @0x2000
  //   0x0740 TD std::exception (SECOND copy, same name, different address)
  constexpr size_t kImgSize = 0x1000;
  u8* img = (u8*)calloc(1, kImgSize);
  check(img != nullptr, "issue20: synthetic EH image allocates");
  if (!img) return;
  const u64 base = (u64)(uintptr_t)img;
  auto put32 = [&](u64 off, u32 v) { memcpy(img + off, &v, 4); };
  auto put_i32 = [&](u64 off, i32 v) { memcpy(img + off, &v, 4); };
  auto put_str = [&](u64 off, const char* s) {
    memcpy(img + off, s, strlen(s) + 1);
  };
  put_str(0x0000 + 16, ".?AVexception@std@@");
  put_str(0x0040 + 16, ".?AVRuntimeError@gog_1_125_1@@");
  put_str(0x0740 + 16, ".?AVexception@std@@");  // second copy, same name
  put_i32(0x0080, 2);
  put32(0x0080 + 4, 0x00a0);
  put32(0x0080 + 8, 0x00c0);
  put32(0x00a0 + 0, 0);
  put32(0x00a0 + 4, 0x0040);
  put_i32(0x00a0 + 20, 16);
  put32(0x00c0 + 0, 0);
  put32(0x00c0 + 4, 0x0000);
  put_i32(0x00c0 + 20, 16);
  put32(0x0100 + 12, 0x0080);
  put32(0x0200 + 0, CXX_EH_MAGIC_EH3);
  put_i32(0x0200 + 4, 10);
  put32(0x0200 + 8, 0x0300);
  put32(0x0200 + 12, 0x0400);
  put32(0x0200 + 16, 0x0500);
  for (int s = 0; s <= 10; ++s) {
    put_i32(0x0300 + (u64)s * 8 + 0, s - 1);
    put32(0x0300 + (u64)s * 8 + 4, 0);
  }
  put_i32(0x0400 + 0, 5);
  put_i32(0x0400 + 4, 5);
  put_i32(0x0400 + 8, 5);
  put_i32(0x0400 + 12, 1);
  put32(0x0400 + 16, 0x0600);
  put_i32(0x0400 + 20, -1);
  put32(0x0500 + 0, 0x1000);
  put_i32(0x0500 + 4, 5);
  put32(0x0500 + 8, 0xFFFFFFFFu);
  put32(0x0600 + 0, CXX_CATCH_CONST | CXX_CATCH_REFERENCE);
  put32(0x0600 + 4, 0x0000);
  put_i32(0x0600 + 8, 0x20);
  put32(0x0600 + 12, 0x2000);

  cxx_func_info fi{};
  memcpy(&fi, img + 0x0200, sizeof(fi));
  const u64 throw_info = base + 0x0100;

  // ---- (b) type-name fallback: catch TD is a DIFFERENT object ----
  // Point the catch clause at the second std::exception TD (0x0740).
  // The CatchableTypeArray still names the first TD (0x0000), so pointer
  // equality fails; only the mangled-name fallback can match.
  put32(0x0600 + 4, 0x0740);
  cxx_catch_clause clause{};
  cxx_catchable_type ct{};
  const int found_name = trt_cxx_find_catch(&fi, base, 5, throw_info, base,
                                            &clause, &ct);
  check(found_name == 1,
        "issue20: catch matches via type name when TDs differ (cross-DLL)");
  check(clause.handler_rva == 0x2000,
        "issue20: name-fallback catch targets handler 0x2000");
  put32(0x0600 + 4, 0x0000);  // restore

  // ---- (c) full personality: trt_CxxFrameHandler3 sets up the catch ----
  // Point the catch at the duplicate std::exception TD @0x0740 (nonzero
  // RVA, same name): clause.type_rva must be nonzero or
  // cxx_transfer_to_catch skips the catch-object write (type_rva 0 means
  // catch(...)). The match then goes through the type-name fallback.
  // Guest EXCEPTION_RECORD (152 bytes) + DISPATCHER_CONTEXT (88 bytes)
  // + a frame buffer the catch object is written into.
  struct guest_ex_record {
    u32 code;
    u32 flags;
    u64 record;
    u64 address;
    u32 num_params;
    u32 pad;
    u64 info[15];
  };
  static_assert(sizeof(guest_ex_record) == 152, "Win64 EXCEPTION_RECORD");
  struct guest_disp_ctx {
    u64 control_pc;
    u64 image_base;
    u64 function_entry;
    u64 establisher_frame;
    u64 target_pc;
    u64 context_record;
    u64 language_handler;
    u64 handler_data;
    u64 history_table;
    u32 scope_index;
    u8 control_pc_is_unwound;
    u8 pad[3];
    u64 non_volatile_regs;
  };
  static_assert(sizeof(guest_disp_ctx) == 88, "Win64 DISPATCHER_CONTEXT");
  const u64 throw_obj = base + 0x0800;  // fake thrown RuntimeError object
  guest_ex_record rec{};
  rec.code = 0xE06D7363u;
  rec.num_params = 4;
  rec.info[0] = 0x19930520ull;
  rec.info[1] = throw_obj;
  rec.info[2] = throw_info;
  rec.info[3] = base;  // throwing image base (throw_image for TD resolve)
  // Real lld C++ layout: handler_data points at a DWORD holding the
  // FuncInfo RVA (0x0200); the personality must resolve it. (Direct
  // FuncInfo-at-handler_data is the fallback; the #18 test covers the
  // direct find_catch path.)
  put32(0x0600 + 4, 0x0740);  // catch std::exception via the duplicate TD
  put32(0x0900, 0x0200);  // FuncInfo RVA slot
  guest_disp_ctx dc{};
  dc.control_pc = base + 0x1000;  // throw PC, in state 5
  dc.image_base = base;
  dc.handler_data = base + 0x0900;  // RVA field -> FuncInfo @0x0200
  static u8 frame_buf[256];
  memset(frame_buf, 0, sizeof(frame_buf));
  static u8 pctx[0x4d0];
  memset(pctx, 0, sizeof(pctx));
  const u64 frame = (u64)(uintptr_t)frame_buf;
  const u32 pret = trt_CxxFrameHandler3((u64)(uintptr_t)&rec, frame,
                                        (u64)(uintptr_t)pctx,
                                        (u64)(uintptr_t)&dc);
  check(pret == 0,
        "issue20: personality returns ContinueSearch on Linux after transfer");
  u64 catch_obj = 0;
  memcpy(&catch_obj, frame_buf + 0x20, sizeof(catch_obj));
  check(catch_obj == throw_obj,
        "issue20: personality writes the catch object to frame+disp_catch_obj");

  free(img);
}

static void test_vcruntime_destruct_exception_object() {
  using DestructFn = void(TRT_GUEST_ABI*)(u64);
  auto destruct = resolve_fn<DestructFn>("vcruntime140.dll",
                                         "__DestructExceptionObject");
  check(destruct != nullptr,
        "vcruntime140.dll __DestructExceptionObject resolves");
  check(resolve_fn<void*>("vcruntime140_app.dll", "__DestructExceptionObject") &&
            resolve_fn<void*>("vcruntime140_1.dll", "__DestructExceptionObject") &&
            resolve_fn<void*>("vcruntime140_1_app.dll",
                              "__DestructExceptionObject"),
        "vcruntime140 _app/_1 variants share __DestructExceptionObject");
  if (!destruct) return;

  // Guest EXCEPTION_RECORD layout (Win64, 152 bytes): code, flags, record,
  // address, num_params, alignment, info[15].
  struct guest_exception_record {
    u32 code;
    u32 flags;
    u64 record;
    u64 address;
    u32 num_params;
    u32 alignment;
    u64 info[15];
  };
  static_assert(sizeof(guest_exception_record) == 152,
                "Win64 EXCEPTION_RECORD is 152 bytes");
  // Wine dlls/msvcrt/cxx.h exception type descriptor: flags, destructor
  // RVA, custom handler, type_info_table.
  struct cxx_exception_type {
    u32 flags;
    u32 destructor;
    u32 custom_handler;
    u32 type_info_table;
  };
  static_assert(sizeof(cxx_exception_type) == 16,
                "C++ exception type descriptor is 16 bytes");

  // Null guest VA returns silently and touches nothing.
  g_vcr_dtor_calls = 0;
  g_vcr_dtor_obj = nullptr;
  destruct(0);
  check(g_vcr_dtor_calls == 0,
        "__DestructExceptionObject with a null record VA returns cleanly");

  u8 object[8] = {};
  cxx_exception_type type{};
  guest_exception_record rec{};
  rec.code = 0xe06d7363u;  // EXCEPTION_CPP / MSVC C++ throw
  rec.num_params = 4;      // CXX_USE_RVA: magic, object, ThrowInfo, image base
  rec.info[1] = (u64)(uintptr_t)object;
  rec.info[2] = (u64)(uintptr_t)&type;
  // The type's destructor is an RVA into the image base held in info[3] and
  // must be non-zero (zero means "no destructor"), so pin the base one byte
  // below the test destructor.
  rec.info[3] = (u64)(uintptr_t)&vcr_test_dtor - 1;
  type.destructor = 1;

  destruct((u64)(uintptr_t)&rec);
  check(g_vcr_dtor_calls == 1 && g_vcr_dtor_obj == (void*)object,
        "__DestructExceptionObject runs the thrown object's destructor once");

  // A non-C++ record code is ignored: no destructor, no crash, no free.
  rec.code = 0xc0000005u;  // EXCEPTION_ACCESS_VIOLATION
  destruct((u64)(uintptr_t)&rec);
  check(g_vcr_dtor_calls == 1,
        "__DestructExceptionObject ignores a non-C++ record code");
}


// CSGO 1.6 (run 35): host fault in CRT strcpy at tiramisu.exe+0x943292.
// Root cause: the x86 arg-count table declared the variadic wsprintf/printf
// family arity 0, so x86_dispatch_import called the host bridge with zero
// arguments and trt_wsprintfA strcpy'd whatever stale pointers RCX/RDX held.
// The fix gives each variadic function its real minimum arity and an exact
// pointer mask, so the guest stack args are translated into the arena.
static void test_csgo_wsprintf_variadic_arity() {
  check(trt_abi_arg_count("user32.dll", "wsprintfA") == 2 &&
            trt_abi_arg_count("user32.dll", "wsprintfW") == 2 &&
            trt_abi_arg_count("user32.dll", "wvsprintfA") == 3 &&
            trt_abi_arg_count("user32.dll", "wvsprintfW") == 3 &&
            trt_abi_arg_count("msvcrt.dll", "printf") == 1 &&
            trt_abi_arg_count("msvcrt.dll", "sprintf") == 2 &&
            trt_abi_arg_count("msvcrt.dll", "snprintf") == 3,
        "variadic wsprintf/printf family has its real minimum arity (CSGO host fault)");
  check(x86_is_cdecl("user32.dll", "wsprintfA") == 1 &&
            x86_is_cdecl("user32.dll", "wvsprintfA") == 1 &&
            x86_is_cdecl("msvcrt.dll", "sprintf") == 1,
        "variadic wsprintf/printf family is cdecl (guest cleans its stack)");

  // End-to-end: guest wsprintfA(out, fmt) copies fmt into the guest buffer.
  x86_context ctx{};
  x86_cpu_init(&ctx);
  if (!ctx.mem.base) {
    check(false, "reserve wsprintf guest address space");
    return;
  }
  check(x86_mem_commit(&ctx, 0x00010000u, 0x40000u) == 0, "commit wsprintf guest code/stack");
  constexpr u32 kOut = 0x00021000, kFmt = 0x00021100, kVa = 0x00021200;
  memcpy(ctx.mem.base + kFmt, "CS1.6", 6);
  memset(ctx.mem.base + kOut, 0, 64);
  ctx.regs.esp = 0x0003F000u;
  ctx.regs.eip = 0xF0000010u;
  int nargs = 0, is_cdecl = 0;
  const auto call = [&](const char* module, const char* name,
                        std::initializer_list<u32> args) {
    ctx.running = 1;
    ctx.execution = X86_EXEC_OK;
    u32 stack = ctx.regs.esp;
    x86_mem_write32(&ctx, stack, 0x10000);
    for (u32 arg : args) {
      stack += 4;
      x86_mem_write32(&ctx, stack, arg);
    }
    return x86_dispatch_import(&ctx, -1, module, name, &nargs, &is_cdecl);
  };
  const u32 wret = call("user32.dll", "wsprintfA", {kOut, kFmt});
  check(wret == 5u && nargs == 2 && is_cdecl == 1 &&
            strcmp(reinterpret_cast<const char*>(ctx.mem.base + kOut), "CS1.6") == 0,
        "wsprintfA copies its format string into the guest buffer (CSGO host fault)");
  memset(ctx.mem.base + kOut, 0, 64);
  const u32 wvret = call("user32.dll", "wvsprintfA", {kOut, kFmt, kVa});
  check(wvret == 5u && nargs == 3 && is_cdecl == 1 &&
            strcmp(reinterpret_cast<const char*>(ctx.mem.base + kOut), "CS1.6") == 0,
        "wvsprintfA copies its format string into the guest buffer");
  // msvcrt sprintf/snprintf with a format string carrying no directives.
  memset(ctx.mem.base + kOut, 0, 64);
  const u32 sret = call("msvcrt.dll", "sprintf", {kOut, kFmt});
  check(sret == 5u && nargs == 2 && is_cdecl == 1 &&
            strcmp(reinterpret_cast<const char*>(ctx.mem.base + kOut), "CS1.6") == 0,
        "sprintf copies a directive-free format string into the guest buffer");
  memset(ctx.mem.base + kOut, 0, 64);
  const u32 nret = call("msvcrt.dll", "snprintf", {kOut, 64u, kFmt});
  check(nret == 5u && nargs == 3 && is_cdecl == 1 &&
            strcmp(reinterpret_cast<const char*>(ctx.mem.base + kOut), "CS1.6") == 0,
        "snprintf copies a directive-free format string into the guest buffer");
}

// Cuphead host fault 0x39541 (telemetry run 38): the UWP watchdog thread
// captured run_guest_trapped's stack-local wd_stop by reference and faulted
// in wd_stop.load() once the launch frame was gone. The watchdog now holds
// the flag via shared_ptr captured by value. src/host/main.cpp is UWP-only
// and is not compiled by the Linux gate, so this test proves the fixed
// pattern itself: a worker thread keeps reading the flag correctly after
// the scope that created it has exited, and observes the stop store.
static void test_cuphead_watchdog_flag_lifetime() {
  std::shared_ptr<std::atomic<bool>> alias;
  std::atomic<int> ticks{0};
  std::atomic<bool> saw_stop{false};
  std::thread worker;
  {
    // Launch frame: creates the flag and the watchdog thread, then dies.
    auto stop = std::make_shared<std::atomic<bool>>(false);
    alias = stop;  // a second owner, like the join guard's copy
    worker = std::thread([stop, &ticks, &saw_stop] {
      while (!stop->load()) {
        ++ticks;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      saw_stop.store(true);
    });
  }  // <-- launch frame dies here; the worker keeps the flag alive
  const int ticks_at_death = ticks.load();
  std::this_thread::sleep_for(std::chrono::milliseconds(25));
  check(ticks.load() > ticks_at_death,
        "watchdog keeps ticking on the shared stop flag after the launch frame dies (Cuphead host fault)");
  alias->store(true);
  if (worker.joinable()) worker.join();
  check(saw_stop.load(),
        "watchdog observes the stop store and exits (Cuphead host fault)");
}


// SORRv52 (telemetry run 44): host fault 0xc0000005 in UCRT expand_time at
// tiramisu.exe+0x91911a. Root cause: the x86 ptr-mask lookup had no entry
// for strftime/wcsftime, so the page-mapped heuristic decided the format
// string was not a pointer when it lived at a guest VA >= 0x80000000
// (above the heuristic's 2GB line) and the host CRT read the raw guest VA.
// The fix gives the time functions explicit masks (strftime/wcsftime 0xD,
// _time64/_gmtime64/_localtime64 0x1). Offline check: dispatch strftime and
// wcsftime with format strings at a high guest VA and confirm the output
// lands in the guest buffer (pre-fix this segfaults the test process).
static void test_sorrv52_strftime_high_va() {
  x86_context ctx{};
  x86_cpu_init(&ctx);
  if (!ctx.mem.base) {
    check(false, "reserve strftime guest address space");
    return;
  }
  check(x86_mem_commit(&ctx, 0x00010000u, 0x40000u) == 0, "commit strftime guest code/stack");
  check(x86_mem_commit(&ctx, 0x80000000u, 0x2000u) == 0, "commit high-VA format string pages");
  constexpr u32 kOut = 0x00021000, kTm = 0x00022000, kWOut = 0x00023000;
  constexpr u32 kFmt = 0x80001000, kWFmt = 0x80001200, kT64 = 0x80000C00;
  // win_tm fields in order: sec, min, hour, mday, mon, year, wday, yday, isdst.
  // 2026-12-09 20:29:00 Wednesday (tm_year is years since 1900).
  const u32 tm_fields[9] = {0, 29, 20, 9, 11, 126, 3, 342, 0};
  for (int i = 0; i < 9; ++i) x86_mem_write32(&ctx, kTm + (u32)i * 4, tm_fields[i]);
  memcpy(ctx.mem.base + kFmt, "%Y-%m-%d %H:%M", 15);
  const u16 wfmt[] = {'%', 'Y', '-', '%', 'm', '-', '%', 'd', 0};
  memcpy(ctx.mem.base + kWFmt, wfmt, sizeof(wfmt));
  memset(ctx.mem.base + kOut, 0, 64);
  ctx.regs.esp = 0x0003F000u;
  ctx.regs.eip = 0xF0000010u;
  int nargs = 0, is_cdecl = 0;
  const auto call = [&](const char* module, const char* name,
                        std::initializer_list<u32> args) {
    ctx.running = 1;
    ctx.execution = X86_EXEC_OK;
    u32 stack = ctx.regs.esp;
    x86_mem_write32(&ctx, stack, 0x10000);
    for (u32 arg : args) {
      stack += 4;
      x86_mem_write32(&ctx, stack, arg);
    }
    return x86_dispatch_import(&ctx, -1, module, name, &nargs, &is_cdecl);
  };
  const u32 sret = call("msvcrt.dll", "strftime", {kOut, 64u, kFmt, kTm});
  check(sret == 16u && nargs == 4 && is_cdecl == 1 &&
            strcmp(reinterpret_cast<const char*>(ctx.mem.base + kOut), "2026-12-09 20:29") == 0,
        "strftime formats through a high-VA format string (SORRv52 host fault)");
  // NOTE: no ucrtbase call here on purpose. ucrtbase.dll is registered
  // TRT_ROUTE_SYSTEM (module_table.cpp), so the dispatch loads the real
  // OS ucrtbase.dll — which does not exist on the Linux test host, and
  // the call returns the synth value instead of formatting. On Xbox the
  // same call resolves to the real UCRT strftime and the mask still
  // applies (lookup_ptr_mask covers ucrtbase via x86_ansi_crt), so the
  // fix covers that route too; only the offline test cannot exercise
  // it. The msvcrt call above pins the mask behavior.
  memset(ctx.mem.base + kWOut, 0, 64);
  const u32 wret = call("msvcrt.dll", "wcsftime", {kWOut, 64u, kWFmt, kTm});
  const u16* wout = reinterpret_cast<const u16*>(ctx.mem.base + kWOut);
  // "2026-12-09" is 10 units: wout[9] is '9', the NUL is at wout[10].
  check(wret == 10u && nargs == 4 && is_cdecl == 1 && wout[0] == '2' && wout[4] == '-' &&
            wout[9] == '9' && wout[10] == 0,
        "wcsftime formats through a high-VA wide format string (SORRv52 host fault)");
  // _time64 with a high-VA out pointer: the bridge writes the time into the
  // arena instead of through the raw guest VA.
  xg_write64(&ctx, kT64, 0);
  const u32 tret = call("msvcrt.dll", "_time64", {kT64});
  const u64 t64 = xg_read64(&ctx, kT64);
  check(tret == (u32)t64 && t64 > 1700000000ULL && t64 < 2000000000ULL,
        "_time64 writes through a high-VA out pointer (SORRv52 host fault)");
  // _gmtime64 with a high-VA input pointer. NOTE: only "no fault on the
  // input" is asserted here — the bridge still returns a truncated host
  // pointer (&t_gmtime_buf), so the guest cannot read the result yet.
  // That return-pointer hole is pre-existing and out of scope for this
  // fix; the mask only stops the host fault on the argument.
  xg_write64(&ctx, kT64 + 16, (u64)t64);
  const u32 gret = call("msvcrt.dll", "_gmtime64", {kT64 + 16});
  check(gret != 0 && nargs == 1 && is_cdecl == 1,
        "_gmtime64 reads a high-VA time pointer without faulting (SORRv52 host fault)");
  x86_mem_free(&ctx);
}

// Shadow Warrior Classic Redux (telemetry run 44): host fault 0xc0000005 in
// sse_fetch/x86_mem_read8 at tiramisu.exe+0x5aa790, worker thread. Root
// cause: a guest worker thread holds a copy of the parent's mem struct
// (4GB arena base + page bitmap) and keeps interpreting after the main
// thread returns; the host then released the reservation under it and the
// next guest-memory read faulted on freed memory. The fix shares a
// teardown flag with every worker and waits for the workers (bounded)
// before the reservation is released. Offline check: spawn a real guest
// worker through the CreateThread bridge running a tight SSE-load loop,
// then free the arena on the main thread; pre-fix the worker segfaults
// the test process, post-fix it exits cleanly and the free returns.
static void test_shadow_warrior_worker_arena_lifetime() {
  x86_context ctx{};
  x86_cpu_init(&ctx);
  if (!ctx.mem.base) {
    check(false, "reserve worker-lifetime guest address space");
    return;
  }
  // The worker spins on this stub until the teardown flag stops it:
  //   0x21000: movups xmm0, [0x22000]   ; SSE guest-memory load (sse_fetch)
  //   0x21007: mov eax, [0x22000]       ; read the counter
  //   0x2100D: add eax, 1
  //   0x21010: mov [0x22000], eax       ; write the counter back
  //   0x21016: jmp -24 (to 0x21000)
  check(x86_mem_commit(&ctx, 0x00020000u, 0x4000u) == 0, "commit worker stub and counter pages");
  static const u8 kStub[] = {
      0x0F, 0x10, 0x05, 0x00, 0x20, 0x02, 0x00,  // movups xmm0, [0x22000]
      0x8B, 0x05, 0x00, 0x20, 0x02, 0x00,        // mov eax, [0x22000]
      0x83, 0xC0, 0x01,                          // add eax, 1
      0x89, 0x05, 0x00, 0x20, 0x02, 0x00,        // mov [0x22000], eax
      0xEB, 0xE8,                                // jmp -24
  };
  memcpy(ctx.mem.base + 0x21000, kStub, sizeof(kStub));
  x86_mem_write32(&ctx, 0x22000, 0);
  ctx.insn_limit = UINT64_MAX;  // spin until the teardown flag, not a limit
  ctx.regs.esp = 0x0003F000u;
  ctx.regs.eip = 0xF0000010u;
  int nargs = 0, is_cdecl = 0;
  const auto call = [&](const char* module, const char* name,
                        std::initializer_list<u32> args) {
    ctx.running = 1;
    ctx.execution = X86_EXEC_OK;
    u32 stack = ctx.regs.esp;
    x86_mem_write32(&ctx, stack, 0x10000);
    for (u32 arg : args) {
      stack += 4;
      x86_mem_write32(&ctx, stack, arg);
    }
    return x86_dispatch_import(&ctx, -1, module, name, &nargs, &is_cdecl);
  };
  const u32 tid_out = 0x00023000u;
  const u32 handle = call("kernel32.dll", "CreateThread", {0u, 0x10000u, 0x21000u, 0u, 0u, tid_out});
  check(handle != 0 && nargs == 6 && !is_cdecl,
        "CreateThread spawns the guest worker (Shadow Warrior host fault)");
  // Let the worker spin up and prove it is executing guest code.
  bool ran = false;
  for (int i = 0; i < 200 && !ran; ++i) {
    if (x86_mem_read32(&ctx, 0x22000) != 0) ran = true;
    else std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  check(ran, "guest worker executes its SSE-load loop before teardown");
  // Teardown: freeing the arena must stop the worker first. Pre-fix this
  // releases the reservation under the spinning worker and segfaults,
  // so reaching this line at all is the assertion (a regression kills
  // the test binary with SIGSEGV instead of printing FAIL).
  x86_mem_free(&ctx);
  check(true, "process survived arena teardown with a spinning worker (Shadow Warrior host fault)");
}

// run53 (Spider-Man Remastered, 0.2.51.0): 46 missing imports, guest_exit
// code 1 after 8s / 0 presents (exit_caller Spider-Man.exe+0x3685fb9,
// last_api GetProcAddress). The thread/mutex/once/error set is the fatal
// core; the locale/iostream half aliases existing implementations. 44 of 46
// are covered here. Residual gap (documented): time_put _Getcat + put have
// no facet implementation yet — only the id DATA export is registered.
static std::atomic<int> g_run53_once_calls{0};
static u32 TRT_GUEST_ABI run53_once_fn(void*) {
  g_run53_once_calls.fetch_add(1);
  return 0;
}
static void test_run53_spiderman_imports() {
  trt_bridge_register_hid();
  trt_bridge_register_sys_extras();
  // --- resolve checks: every covered symbol must resolve (not the stub) ---
  auto mtx_init = resolve_fn<i32(TRT_GUEST_ABI*)(void*, i32)>("msvcp140.dll", "_Mtx_init");
  auto mtx_init_in_situ = resolve_fn<void(TRT_GUEST_ABI*)(void*, i32)>("msvcp140.dll", "_Mtx_init_in_situ");
  auto mtx_destroy = resolve_fn<void(TRT_GUEST_ABI*)(void*)>("msvcp140.dll", "_Mtx_destroy");
  auto mtx_destroy_in_situ = resolve_fn<void(TRT_GUEST_ABI*)(void*)>("msvcp140.dll", "_Mtx_destroy_in_situ");
  auto mtx_current_owns = resolve_fn<i32(TRT_GUEST_ABI*)(void*)>("msvcp140.dll", "_Mtx_current_owns");
  auto mtx_lock = resolve_fn<i32(TRT_GUEST_ABI*)(void*)>("msvcp140.dll", "_Mtx_lock");
  auto mtx_unlock = resolve_fn<i32(TRT_GUEST_ABI*)(void*)>("msvcp140.dll", "_Mtx_unlock");
  auto cnd_init = resolve_fn<i32(TRT_GUEST_ABI*)(void*)>("msvcp140.dll", "_Cnd_init");
  auto cnd_destroy = resolve_fn<void(TRT_GUEST_ABI*)(void*)>("msvcp140.dll", "_Cnd_destroy");
  auto thrd_start = resolve_fn<i32(TRT_GUEST_ABI*)(void*, void*, void*)>("msvcp140.dll", "_Thrd_start");
  auto thrd_detach = resolve_fn<void(TRT_GUEST_ABI*)(void*)>("msvcp140.dll", "_Thrd_detach");
  auto thrd_hw = resolve_fn<u32(TRT_GUEST_ABI*)()>("msvcp140.dll", "_Thrd_hardware_concurrency");
  auto thrd_yield = resolve_fn<void(TRT_GUEST_ABI*)()>("msvcp140.dll", "_Thrd_yield");
  auto thrd_join = resolve_fn<i32(TRT_GUEST_ABI*)(void*)>("msvcp140.dll", "_Thrd_join");
  auto lock_spin = resolve_fn<void(TRT_GUEST_ABI*)()>("msvcp140.dll", "_Lock_shared_ptr_spin_lock");
  auto unlock_spin = resolve_fn<void(TRT_GUEST_ABI*)()>("msvcp140.dll", "_Unlock_shared_ptr_spin_lock");
  auto execute_once = resolve_fn<i32(TRT_GUEST_ABI*)(void*, void*, void*)>("msvcp140.dll", "_Execute_once");
  auto winerror_map = resolve_fn<i32(TRT_GUEST_ABI*)(i32)>("msvcp140.dll", "?_Winerror_map@std@@YAHH@Z");
  auto winerror_msg = resolve_fn<u32(TRT_GUEST_ABI*)(u32, char*, u32)>("msvcp140.dll", "?_Winerror_message@std@@YAKKPEADK@Z");
  auto syserror_map = resolve_fn<const char*(TRT_GUEST_ABI*)(i32)>("msvcp140.dll", "?_Syserror_map@std@@YAPEBDH@Z");
  auto throw_c_error = resolve_fn<void(TRT_GUEST_ABI*)(i32)>("msvcp140.dll", "?_Throw_C_error@std@@YAXH@Z");
  auto xbad_alloc = resolve_fn<void(TRT_GUEST_ABI*)()>("msvcp140.dll", "?_Xbad_alloc@std@@YAXXZ");
  auto xtime_ticks = resolve_fn<i64(TRT_GUEST_ABI*)(void*)>("msvcp140.dll", "_Xtime_get_ticks");
  auto loc_new = resolve_fn<void*(TRT_GUEST_ABI*)(const void*)>("msvcp140.dll", "?_New_Locimp@_Locimp@locale@std@@CAPEAV123@AEBV123@@Z");
  auto loc_addfac = resolve_fn<void(TRT_GUEST_ABI*)(void*, void*, u64)>("msvcp140.dll", "?_Addfac@_Locimp@locale@std@@AEAAXPEAVfacet@23@_K@Z");
  auto loc_decref = resolve_fn<void*(TRT_GUEST_ABI*)(void*)>("msvcp140.dll", "?_Decref@facet@locale@std@@UEAAPEAV_Facet_base@3@XZ");
  auto loc_incref = resolve_fn<void(TRT_GUEST_ABI*)(void*)>("msvcp140.dll", "?_Incref@facet@locale@std@@UEAAXXZ");
  auto uncaught = resolve_fn<bool(TRT_GUEST_ABI*)()>("msvcp140.dll", "?uncaught_exception@std@@YA_NXZ");
  auto loc_init = resolve_fn<void*(TRT_GUEST_ABI*)(u8)>("msvcp140.dll", "?_Init@locale@std@@CAPEAV_Locimp@12@_N@Z");
  auto loc_id_op = resolve_fn<u64(TRT_GUEST_ABI*)(void*)>("msvcp140.dll", "??Bid@locale@std@@QEAA_KXZ");
  auto codecvt_getcat = resolve_fn<u64(TRT_GUEST_ABI*)(void**, const void*)>("msvcp140.dll", "?_Getcat@?$codecvt@_WDU_Mbstatet@@@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z");
  auto codecvt_id = resolve_fn<u64*>("msvcp140.dll", "?id@?$codecvt@_WDU_Mbstatet@@@std@@2V0locale@2@A");
  auto codecvt_ctor = resolve_fn<void*(TRT_GUEST_ABI*)(void*, u64)>("msvcp140.dll", "??0?$codecvt@_WDU_Mbstatet@@@std@@QEAA@_K@Z");
  auto codecvt_dtor = resolve_fn<void(TRT_GUEST_ABI*)(void*)>("msvcp140.dll", "??1?$codecvt@_WDU_Mbstatet@@@std@@MEAA@XZ");
  auto codecvt_in = resolve_fn<i32(TRT_GUEST_ABI*)(void*, void*, const char*, const char*, const char**, wchar_t*, wchar_t*, wchar_t**)>("msvcp140.dll", "?in@?$codecvt@_WDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEA_W3AEAPEA_W@Z");
  auto codecvt_out = resolve_fn<i32(TRT_GUEST_ABI*)(void*, void*, const wchar_t*, const wchar_t*, const wchar_t**, char*, char*, char**)>("msvcp140.dll", "?out@?$codecvt@_WDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEB_W1AEAPEB_WPEAD3AEAPEAD@Z");
  auto os_print_uint = resolve_fn<void*(TRT_GUEST_ABI*)(void*, u32)>("msvcp140.dll", "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@I@Z");
  auto os_print_ull = resolve_fn<void*(TRT_GUEST_ABI*)(void*, u64)>("msvcp140.dll", "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@_K@Z");
  auto is_read_float = resolve_fn<void*(TRT_GUEST_ABI*)(void*, float*)>("msvcp140.dll", "??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@AEAM@Z");
  auto yarn_assign = resolve_fn<void*(TRT_GUEST_ABI*)(void*, const char*)>("msvcp140.dll", "??4?$_Yarn@D@std@@QEAAAEAV01@PEBD@Z");
  auto setw_fn = resolve_fn<void*(TRT_GUEST_ABI*)(void*, i64)>("msvcp140.dll", "?setw@std@@YA?AU?$_Smanip@_J@1@_J@Z");
  auto ios_getloc = resolve_fn<void*(TRT_GUEST_ABI*)(void*, void*)>("msvcp140.dll", "?getloc@ios_base@std@@QEBA?AVlocale@2@XZ");
  auto time_put_id = resolve_fn<u64*>("msvcp140.dll", "?id@?$time_put@DV?$ostreambuf_iterator@DU?$char_traits@D@std@@@std@@@std@@2V0locale@2@A");
  auto ags_create = resolve_fn<i32(TRT_GUEST_ABI*)(void*, void*, void*, void*, void**, void**, void**)>("amd_ags_x64.dll", "agsDriverExtensionsDX11_CreateDevice");
  auto ags_destroy = resolve_fn<i32(TRT_GUEST_ABI*)(void*)>("amd_ags_x64.dll", "agsDriverExtensionsDX11_DestroyDevice");
  auto ags_queue = resolve_fn<i32(TRT_GUEST_ABI*)(void*, u32)>("amd_ags_x64.dll", "agsDriverExtensionsDX11_SetMaxAsyncCompileQueueDepth");
  auto cm_map = resolve_fn<u32(TRT_GUEST_ABI*)(u32, u32)>("cfgmgr32.dll", "CM_MapCrToWin32Err");
  // CM_MapCrToWin32Err is Cfgmgr32.dll-only (E21): do NOT resolve it from
  // setupapi.dll. CM_Get_DevNode_PropertyW IS forwarded by setupapi.dll.
  auto cm_prop_setupapi = resolve_fn<u32(TRT_GUEST_ABI*)(u32, u32, u32*, u8*, u32*, u32)>("setupapi.dll", "CM_Get_DevNode_PropertyW");
  auto cm_prop = resolve_fn<u32(TRT_GUEST_ABI*)(u32, u32, u32*, u8*, u32*, u32)>("cfgmgr32.dll", "CM_Get_DevNode_PropertyW");
  auto report_fault = resolve_fn<i32(TRT_STDCALL*)(void*, u32)>("faultrep.dll", "ReportFault");
  auto type_hash = resolve_fn<u64(TRT_GUEST_ABI*)(const void*)>("vcruntime140.dll", "__std_type_info_hash");
  check(mtx_init && mtx_init_in_situ && mtx_destroy && mtx_destroy_in_situ &&
            mtx_current_owns && mtx_lock && mtx_unlock && cnd_init && cnd_destroy &&
            thrd_start && thrd_detach && thrd_hw && thrd_yield && thrd_join &&
            lock_spin && unlock_spin && execute_once && winerror_map && winerror_msg &&
            syserror_map && throw_c_error && xbad_alloc && xtime_ticks && loc_new &&
            loc_addfac && loc_decref && loc_incref && uncaught && loc_init && loc_id_op &&
            codecvt_getcat && codecvt_id && codecvt_ctor && codecvt_dtor && codecvt_in &&
            codecvt_out && os_print_uint && os_print_ull && is_read_float && yarn_assign &&
            setw_fn && ios_getloc && time_put_id && ags_create && ags_destroy && ags_queue &&
            cm_map && cm_prop_setupapi && cm_prop && report_fault && type_hash,
        "run53 all 44 covered Spider-Man imports resolve (msvcp140/vcruntime/AGS/CFGMGR32/faultrep)");
  // --- _Mtx_ heap round-trip + _Mtx_current_owns transitions ---
  if (mtx_init && mtx_lock && mtx_unlock && mtx_current_owns && mtx_destroy) {
    void* slot = nullptr;
    check(mtx_init(&slot, 0) == 0 && slot != nullptr, "run53 _Mtx_init allocates a heap mutex");
    check(mtx_current_owns(slot) == 0, "run53 _Mtx_current_owns false before lock");
    check(mtx_lock(slot) == 0, "run53 _Mtx_lock on heap mutex");
    check(mtx_current_owns(slot) == 1, "run53 _Mtx_current_owns true while held");
    check(mtx_lock(slot) == 0, "run53 _Mtx_lock recurses");
    check(mtx_unlock(slot) == 0 && mtx_current_owns(slot) == 1, "run53 _Mtx_current_owns still true after one unlock of a recursive lock");
    check(mtx_unlock(slot) == 0 && mtx_current_owns(slot) == 0, "run53 _Mtx_current_owns false after full unlock");
    mtx_destroy(&slot);
    check(slot == nullptr, "run53 _Mtx_destroy nulls the slot");
  }
  // --- _Mtx_ in-situ round-trip (stack object, as the game uses it) ---
  if (mtx_init_in_situ && mtx_destroy_in_situ && mtx_lock && mtx_unlock && mtx_current_owns) {
    alignas(8) u8 mtx_obj[64]{};
    mtx_init_in_situ(mtx_obj, 0);
    check(mtx_lock(mtx_obj) == 0 && mtx_current_owns(mtx_obj) == 1, "run53 _Mtx_init_in_situ + lock + current_owns");
    check(mtx_unlock(mtx_obj) == 0 && mtx_current_owns(mtx_obj) == 0, "run53 in-situ mutex unlock clears ownership");
    mtx_destroy_in_situ(mtx_obj);
  }
  // --- _Cnd_ heap round-trip ---
  if (cnd_init && cnd_destroy) {
    void* slot = nullptr;
    check(cnd_init(&slot) == 0 && slot != nullptr, "run53 _Cnd_init allocates a heap condition variable");
    cnd_destroy(&slot);
    check(slot == nullptr, "run53 _Cnd_destroy nulls the slot");
  }
  // --- _Thrd_ : hardware_concurrency, yield, start+join (real thread) ---
  if (thrd_hw) check(thrd_hw() >= 1, "run53 _Thrd_hardware_concurrency >= 1");
  if (thrd_yield) { thrd_yield(); check(true, "run53 _Thrd_yield returns"); }
  if (thrd_start && thrd_join) {
    static std::atomic<int> g_run53_thr_ran{0};
    struct run53_thr_fn {
      static u32 TRT_GUEST_ABI run(void*) {
        g_run53_thr_ran.store(1);
        return 0;
      }
    };
    void* thr = nullptr;
    g_run53_thr_ran.store(0);
    check(thrd_start(&thr, (void*)&run53_thr_fn::run, nullptr) == 0 && thr != nullptr,
          "run53 _Thrd_start spawns a thread");
    if (thr) {
      check(thrd_join(thr) == 0, "run53 _Thrd_join waits for the started thread");
      check(g_run53_thr_ran.load() == 1, "run53 _Thrd_start thread ran to completion");
      thrd_detach(thr);
    }
  }
  // --- spin lock round-trip + _Execute_once (exactly once) ---
  if (lock_spin && unlock_spin) {
    lock_spin();
    unlock_spin();
    check(true, "run53 shared_ptr spin lock round-trip");
  }
  if (execute_once) {
    struct once_flag53 { void* mtx; i32 done; };
    once_flag53 flag{nullptr, 0};
    g_run53_once_calls.store(0);
    check(execute_once(&flag, (void*)&run53_once_fn, nullptr) == 0, "run53 _Execute_once returns success");
    check(g_run53_once_calls.load() == 1, "run53 _Execute_once calls the callback once");
    check(execute_once(&flag, (void*)&run53_once_fn, nullptr) == 0, "run53 _Execute_once second call returns success");
    check(g_run53_once_calls.load() == 1, "run53 _Execute_once does not call the callback twice");
  }
  // --- error maps / messages / xtime ---
  if (winerror_map) {
    check(winerror_map(2) == 2 && winerror_map(5) == 13 && winerror_map(8) == 12 &&
              winerror_map(183) == 17 && winerror_map(206) == 36,
          "run53 _Winerror_map maps Win32 errors to errc values");
  }
  if (syserror_map) {
    const char* s = syserror_map(2);
    check(s && s[0] != '\0', "run53 _Syserror_map returns a readable message");
    check(syserror_map(2) == s, "run53 _Syserror_map caches per errno");
  }
  if (winerror_msg) {
    char buf[64]{};
    const u32 n = winerror_msg(2, buf, sizeof(buf));
    check(n > 0 && buf[0] != '\0', "run53 _Winerror_message formats an error message");
  }
  if (xtime_ticks) {
    alignas(8) u8 xt[16]{};
    const i64 ns = xtime_ticks(xt);
    i64 sec = 0;
    i32 nsec = 0;
    memcpy(&sec, xt, 8);
    memcpy(&nsec, xt + 8, 4);
    check(ns > 0 && sec > 0 && nsec >= 0 && nsec < 1000000000 &&
              ns == sec * 1000000000LL + nsec,
          "run53 _Xtime_get_ticks fills a sane _Timespec64 and returns nanoseconds");
  }
  // --- locale id operator: stable, nonzero, stored in the id object ---
  if (loc_id_op) {
    alignas(8) u64 id_obj = 0;
    const u64 id1 = loc_id_op(&id_obj);
    const u64 id2 = loc_id_op(&id_obj);
    check(id1 != 0 && id1 == id2 && id_obj == id1, "run53 locale::id::operator size_t assigns a stable nonzero id");
  }
  if (loc_init) check(loc_init(0) != nullptr, "run53 locale::_Init returns the global locale");
  // --- setw builds a _Smanip{pfunc, 42} ---
  if (setw_fn) {
    alignas(8) u8 sm[16]{};
    void* ret = setw_fn(sm, 42);
    void* pfunc = nullptr;
    i64 val = 0;
    memcpy(&pfunc, sm, 8);
    memcpy(&val, sm + 8, 8);
    check(ret == sm && pfunc != nullptr && val == 42, "run53 setw builds _Smanip with the width value");
  }
  // --- ios_base::getloc on a null stream: returns ret, zero-filled ---
  if (ios_getloc) {
    // A locale object is loc_size == 16 bytes on x64/140 (offsets table in
    // trt_msvcp140_core.inc); only those 16 are written.
    alignas(8) u8 loc[16]{};
    memset(loc, 0xAA, sizeof(loc));
    void* ret = ios_getloc(nullptr, loc);
    bool all_zero = true;
    for (size_t i = 0; i < sizeof(loc); ++i) all_zero &= (loc[i] == 0);
    check(ret == loc && all_zero, "run53 ios_base::getloc on null returns a zero locale");
  }
  // --- AGS DX11 honest stubs return AGS_FAILURE (1) ---
  if (ags_create && ags_destroy && ags_queue) {
    check(ags_create(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr) == 1,
          "run53 agsDriverExtensionsDX11_CreateDevice returns AGS_FAILURE");
    check(ags_destroy(nullptr) == 1, "run53 agsDriverExtensionsDX11_DestroyDevice returns AGS_FAILURE");
    check(ags_queue(nullptr, 0) == 1, "run53 agsDriverExtensionsDX11_SetMaxAsyncCompileQueueDepth returns AGS_FAILURE");
  }
  // --- CFGMGR32: correct codes (w32api cfgmgr32.h / Wine test) ---
  if (cm_map) {
    check(cm_map(0, 31) == 0 && cm_map(0x0D, 31) == 1168 && cm_map(0x1A, 31) == 122 &&
              cm_map(0x77, 99) == 99,
          "run53 CM_MapCrToWin32Err maps CR codes and returns the default for unknown codes");
  }
  if (cm_prop) check(cm_prop(0, 0, nullptr, nullptr, nullptr, 0) == 0x03,
                     "R10 CM_Get_DevNode_PropertyW null key = CR_INVALID_POINTER");
  {  // cfgmgr32 alias: Locate/Parent/Get_Device_IDA resolve from cfgmgr32.dll too
    auto cm_locate = resolve_fn<i32(TRT_GUEST_ABI*)(u32*, const char*, u32)>("cfgmgr32.dll", "CM_Locate_DevNodeA");
    auto cm_parent = resolve_fn<i32(TRT_GUEST_ABI*)(u32*, u32, u32)>("cfgmgr32.dll", "CM_Get_Parent");
    auto cm_id = resolve_fn<i32(TRT_GUEST_ABI*)(u32, char*, u32, u32)>("cfgmgr32.dll", "CM_Get_Device_IDA");
    u32 devinst = 0, parent = 1; char idbuf[128] = {};
    check(cm_locate && cm_parent && cm_id &&
              cm_locate(&devinst, "HID\\VID_045E&PID_0752\\6&0&0&0000", 0) == 0 && devinst != 0 &&
              cm_parent(&parent, devinst, 0) == 0 && parent != 0 &&
              cm_id(devinst, idbuf, sizeof(idbuf), 0) == 0 && idbuf[0] != 0,
          "cfgmgr32 CM_Locate_DevNodeA/CM_Get_Parent/CM_Get_Device_IDA resolve and behave");
  }
  // --- faultrep + type_info hash ---
  if (report_fault) check(report_fault(nullptr, 0) != 0, "run53 ReportFault returns TRUE");
  if (type_hash) {
    alignas(8) u8 ti1[16]{};
    alignas(8) u8 ti2[16]{};
    memcpy(ti1 + 8, ".?AVH@", 6);
    memcpy(ti2 + 8, ".?AVI@", 6);
    const u64 h1 = type_hash(ti1);
    check(h1 != 0 && type_hash(ti1) == h1 && type_hash(ti2) != h1,
          "run53 __std_type_info_hash is stable per name and differs per name");
  }
  // NOTE (run53 residual gap): time_put _Getcat + put have no facet
  // implementation in the bridge yet — only the id DATA export above is
  // registered, so they are deliberately NOT asserted here.
}


// BAD_PE misreport (Stay Out #17/#19): an SEH raised inside trt_map_pe must
// be reported as MAP_SEH with the real exception code, never as BAD_PE.
static void test_badpe_seh_not_bad_pe() {
  char detail[256] = {};
  const int rc = trt_map_seh_error(0x80000003u, 0x1234, detail, sizeof(detail));
  check(rc == TRT_ERR_MAP_SEH, "badpe SEH maps to MAP_SEH");
  check(rc != TRT_ERR_BAD_PE, "badpe MAP_SEH code differs from BAD_PE");
  check(strstr(detail, "0x80000003") != nullptr, "badpe detail carries the SEH code");
  check(strstr(detail, "breakpoint") != nullptr, "badpe detail names the breakpoint");
  memset(detail, 0, sizeof(detail));
  check(trt_map_seh_error(0xc0000005u, 0x0, detail, sizeof(detail)) == TRT_ERR_MAP_SEH,
        "badpe access violation maps to MAP_SEH");
  check(strstr(detail, "access violation") != nullptr, "badpe detail names access violation");
  memset(detail, 0, sizeof(detail));
  check(trt_map_seh_error(0xe06d7363u, 0x0, detail, sizeof(detail)) == TRT_ERR_MAP_SEH,
        "badpe C++ exception maps to MAP_SEH");
  check(strstr(detail, "C++ exception") != nullptr, "badpe detail names C++ exception");
  check(strstr(trt_errstr(TRT_ERR_MAP_SEH), "MAP_SEH") != nullptr,
        "badpe errstr names MAP_SEH");
  check(strstr(trt_errstr(TRT_ERR_MAP_SEH), "BAD_PE") == nullptr,
        "badpe errstr for MAP_SEH is not BAD_PE");
  check(strstr(trt_errstr(TRT_ERR_BAD_PE), "BAD_PE") != nullptr,
        "badpe errstr for BAD_PE still names BAD_PE");
}

// run54: the 21 MSVCP140 imports Old School RuneScape still lacked after
// run53 (0.2.47.0 code-51 record). All must resolve; the facet/_Getcat/
// sleep/exception_ptr behaviours are exercised below.
static void test_run54_osrs_imports() {
  trt_bridge_register_hid();
  trt_bridge_register_sys_extras();
  auto locinfo_ctor = resolve_fn<void*(TRT_GUEST_ABI*)(void*, const char*)>("msvcp140.dll", "??0_Locinfo@std@@QEAA@PEBD@Z");
  auto facet_ctor = resolve_fn<void*(TRT_GUEST_ABI*)(void*, u64)>("msvcp140.dll", "??0facet@locale@std@@IEAA@_K@Z");
  auto locinfo_dtor = resolve_fn<void(TRT_GUEST_ABI*)(void*)>("msvcp140.dll", "??1_Locinfo@std@@QEAA@XZ");
  auto is_read_int = resolve_fn<void*(TRT_GUEST_ABI*)(void*, void*)>("msvcp140.dll", "??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@AEAH@Z");
  auto os_print_ulong = resolve_fn<void*(TRT_GUEST_ABI*)(void*, u32)>("msvcp140.dll", "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@K@Z");
  auto facet_vtbl = resolve_fn<void**>("msvcp140.dll", "??_7facet@locale@std@@6B@");
  auto facet_base_vtbl = resolve_fn<void**>("msvcp140.dll", "??_7_Facet_base@std@@6B@");
  auto ctype_getcat = resolve_fn<u64(TRT_GUEST_ABI*)(void**, const void*)>("msvcp140.dll", "?_Getcat@?$ctype@D@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z");
  auto time_getcat = resolve_fn<u64(TRT_GUEST_ABI*)(void**, const void*)>("msvcp140.dll", "?_Getcat@?$time_get@DV?$istreambuf_iterator@DU?$char_traits@D@std@@@std@@@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z");
  auto raise_handler = resolve_fn<void**>("msvcp140.dll", "?_Raise_handler@std@@3P6AXAEBVexception@stdext@@@ZEA");
  auto xinvalid_arg = resolve_fn<void(TRT_GUEST_ABI*)(const char*)>("msvcp140.dll", "?_Xinvalid_argument@std@@YAXPEBD@Z");
  auto ep_copy = resolve_fn<void(TRT_GUEST_ABI*)(void*, const void*)>("msvcp140.dll", "?__ExceptionPtrCopy@@YAXPEAXPEBX@Z");
  auto ep_create = resolve_fn<void(TRT_GUEST_ABI*)(void*)>("msvcp140.dll", "?__ExceptionPtrCreate@@YAXPEAX@Z");
  auto ep_destroy = resolve_fn<void(TRT_GUEST_ABI*)(void*)>("msvcp140.dll", "?__ExceptionPtrDestroy@@YAXPEAX@Z");
  auto ep_rethrow = resolve_fn<void(TRT_GUEST_ABI*)(const void*)>("msvcp140.dll", "?__ExceptionPtrRethrow@@YAXPEBX@Z");
  auto ep_tobool = resolve_fn<u8(TRT_GUEST_ABI*)(const void*)>("msvcp140.dll", "?__ExceptionPtrToBool@@YA_NPEBX@Z");
  auto classic = resolve_fn<void*(TRT_GUEST_ABI*)()>("msvcp140.dll", "?classic@locale@std@@SAAEBV12@XZ");
  auto tg_get = resolve_fn<void*(TRT_GUEST_ABI*)(void*, void*, const void*, const void*, void*, i32*, void*, char)>("msvcp140.dll", "?get@?$time_get@DV?$istreambuf_iterator@DU?$char_traits@D@std@@@std@@@std@@QEBA?AV?$istreambuf_iterator@DU?$char_traits@D@std@@@2@V32@0AEAVios_base@2@AEAHPEAUtm@@D@Z");
  auto tg_id = resolve_fn<u64*>("msvcp140.dll", "?id@?$time_get@DV?$istreambuf_iterator@DU?$char_traits@D@std@@@std@@@std@@2V0locale@2@A");
  auto imbue = resolve_fn<void*(TRT_GUEST_ABI*)(void*, void*, const void*)>("msvcp140.dll", "?imbue@?$basic_ios@DU?$char_traits@D@std@@@std@@QEAA?AVlocale@2@AEBV32@@Z");
  auto thrd_sleep = resolve_fn<i32(TRT_GUEST_ABI*)(const void*)>("msvcp140.dll", "_Thrd_sleep");
  check(locinfo_ctor && facet_ctor && locinfo_dtor && is_read_int && os_print_ulong &&
            facet_vtbl && facet_base_vtbl && ctype_getcat && time_getcat &&
            raise_handler && xinvalid_arg && ep_copy && ep_create && ep_destroy &&
            ep_rethrow && ep_tobool && classic && tg_get && tg_id && imbue && thrd_sleep,
        "run54 all 21 OSRS imports resolve (msvcp140)");
  // _Thrd_sleep: null and already-past times return -1 (no sleep).
  if (thrd_sleep) {
    check(thrd_sleep(nullptr) == -1, "run54 _Thrd_sleep(null) returns -1");
    struct xtime { i64 sec; i32 nsec; } past{0, 0};
    check(thrd_sleep(&past) == -1, "run54 _Thrd_sleep(past time) returns -1");
  }
  // _Locinfo ctor/dtor round-trip (stack object, name "C").
  if (locinfo_ctor && locinfo_dtor) {
    alignas(8) u8 li[64]{};
    check(locinfo_ctor(li, "C") == (void*)li, "run54 _Locinfo ctor returns self");
    locinfo_dtor(li);
    check(true, "run54 _Locinfo dtor completes");
  }
  // facet ctor: vptr is the base facet vtable, refs stored.
  if (facet_ctor && facet_vtbl) {
    alignas(8) u8 f[16]{};
    check(facet_ctor(f, 3) == (void*)f, "run54 facet ctor returns self");
    void* vptr = nullptr;
    memcpy(&vptr, f, sizeof(vptr));
    check(vptr == (void*)facet_vtbl, "run54 facet ctor sets the facet vtable");
    i32 refs = 0;
    memcpy(&refs, f + 8, sizeof(refs));
    check(refs == 3, "run54 facet ctor stores the ref count");
    // The facet vtable slots are the dtor / _Incref / _Decref.
    check(facet_vtbl[0] != nullptr && facet_vtbl[1] != nullptr && facet_vtbl[2] != nullptr,
          "run54 facet vtable has dtor/incref/decref");
    check(facet_base_vtbl[0] != nullptr, "run54 _Facet_base vtable has a dtor");
  }
  // _Getcat: ctype returns category 2, time_get returns 16, and each creates
  // a facet with the right vtable.
  if (ctype_getcat && facet_vtbl) {
    void* f = nullptr;
    check(ctype_getcat(&f, nullptr) == 2, "run54 ctype::_Getcat returns category 2");
    check(f != nullptr, "run54 ctype::_Getcat creates a facet");
    if (f) {
      void* vptr = nullptr;
      memcpy(&vptr, f, sizeof(vptr));
      check(vptr != (void*)facet_vtbl, "run54 ctype facet uses the ctype vtable, not the base facet vtable");
    }
  }
  if (time_getcat && facet_vtbl) {
    void* f = nullptr;
    check(time_getcat(&f, nullptr) == 16, "run54 time_get::_Getcat returns category 16");
    check(f != nullptr, "run54 time_get::_Getcat creates a facet");
  }
  // locale::classic returns a locale object whose _Locimp* is non-null.
  if (classic) {
    void* loc = classic();
    check(loc != nullptr, "run54 locale::classic returns a locale");
    if (loc) {
      void* imp = nullptr;
      memcpy(&imp, (char*)loc + 8, sizeof(imp));
      check(imp != nullptr, "run54 locale::classic locale holds a _Locimp");
    }
  }
  // _Raise_handler is a null function-pointer variable initially.
  if (raise_handler) {
    check(*raise_handler == nullptr, "run54 _Raise_handler starts null");
  }
  // __ExceptionPtr*: an empty exception_ptr is false, copies, and destroys.
  if (ep_tobool && ep_copy && ep_destroy && ep_create) {
    alignas(8) u8 ep1[16]{}, ep2[16]{};
    check(ep_tobool(ep1) == 0, "run54 __ExceptionPtrToBool(empty) is false");
    ep_copy(ep2, ep1);
    check(ep_tobool(ep2) == 0, "run54 __ExceptionPtrCopy(empty) stays empty");
    ep_create(ep1);
    check(ep_tobool(ep1) == 0, "run54 __ExceptionPtrCreate with no current exception is empty");
    ep_destroy(ep1);
    ep_destroy(ep2);
    check(true, "run54 __ExceptionPtrDestroy(empty) completes");
  }
  // time_get::id DATA resolves.
  check(tg_id != nullptr, "run54 time_get::id DATA resolves");
}


// AVIFIL32 (Wine dlls/avifil32 port): write/read round-trip + failure paths.
// Must FAIL on the old stub surface (every open returned AVIERR_BADFORMAT)
// and PASS on the real parser. Files land in the worktree root (the gate
// runs from there) and are removed at the end of the test.
static void test_avifil32() {
  trt_bridge_register_avifil32();
  // Mount Z: to the absolute cwd: the VFS case-insensitive resolver turns
  // a relative "." mount into "/./..." for files that do not exist yet,
  // which points at the filesystem root and breaks OF_CREATE.
  char avi_cwd[1024];
  if (!getcwd(avi_cwd, sizeof(avi_cwd))) {
    check(false, "avifil32 test cwd");
    return;
  }
  trt_vfs_mount("Z:", avi_cwd);
  trt_vfs_set_cwd("Z:\\");

  // Local Win32 layouts (must match the bridge's exactly).
  struct avi_bih {
    u32 size;
    i32 width, height;
    u16 planes, bit_count;
    u32 compression, size_image;
    i32 x_pels, y_pels;
    u32 clr_used, clr_important;
  };
  struct __attribute__((packed)) avi_wfx {
    u16 format_tag, channels;
    u32 samples_per_sec, avg_bytes_per_sec;
    u16 block_align, bits_per_sample, size;
  };
  struct avi_sinfo_a {
    u32 fcc_type, fcc_handler, flags, caps;
    u16 priority, language;
    u32 scale, rate, start, length, initial_frames, suggested_buffer_size;
    u32 quality, sample_size;
    i32 left, top, right, bottom;
    u32 edit_count, format_change_count;
    char name[64];
  };
  struct avi_finfo_a {
    u32 max_bytes_per_sec, flags, caps, streams, suggested_buffer_size;
    u32 width, height, scale, rate, length, edit_count;
    char file_type[64];
  };
  struct avi_comp_opt {
    u32 fcc_type, fcc_handler, key_frame_every, quality, bytes_per_sec, flags;
    void* format;
    u32 format_size;
    void* parms;
    u32 parms_size;
    u32 interleave_every;
  };
  static_assert(sizeof(avi_bih) == 40, "BITMAPINFOHEADER is 40 bytes");
  static_assert(sizeof(avi_wfx) == 18, "WAVEFORMATEX is 18 bytes");
  static_assert(sizeof(avi_sinfo_a) == 140, "AVISTREAMINFOA is 140 bytes");
  static_assert(sizeof(avi_finfo_a) == 108, "AVIFILEINFOA is 108 bytes");

  constexpr i32 kOk = 0;
  constexpr i32 kBadFormat = (i32)0x80044066u;
  constexpr i32 kFileOpen = (i32)0x8004406Fu;
  constexpr i32 kNoData = (i32)0x80044073u;
  constexpr i32 kUnsupported = (i32)0x80044065u;
  constexpr u32 kOfReadWrite = 2;
  constexpr u32 kOfCreate = 0x1000;
  constexpr u32 kVids = 0x73646976u;  // 'vids'
  constexpr u32 kAuds = 0x73647561u;  // 'auds'
  constexpr u32 kKeyFrame = 0x10;

  std::filesystem::remove("avifil32-test.avi");
  std::filesystem::remove("avifil32-audio.avi");
  std::filesystem::remove("avifil32-comp.avi");
  std::filesystem::remove("avifil32-nope.avi");

  // ---- failure paths ----
  check(avi_AVIFileInit() == kOk, "avifil32 AVIFileInit is a no-op success");
  void* f = nullptr;
  check(avi_AVIFileOpenA(&f, "Z:\\\\avifil32-nope.avi", 0, nullptr) == kFileOpen &&
            f == nullptr,
        "avifil32 open of a missing file -> AVIERR_FILEOPEN");
  {
    FILE* g = fopen("avifil32-nope.avi", "wb");
    const char junk[32] = "this is not an avi file";
    if (g) {
      fwrite(junk, 1, sizeof(junk), g);
      fclose(g);
    }
  }
  check(avi_AVIFileOpenA(&f, "Z:\\\\avifil32-nope.avi", 0, nullptr) == kBadFormat &&
            f == nullptr,
        "avifil32 open of garbage -> AVIERR_BADFORMAT");
  std::filesystem::remove("avifil32-nope.avi");

  // ---- write path: 2x2 BI_RGB video, 3 frames of 16 bytes ----
  void* file = nullptr;
  check(avi_AVIFileOpenA(&file, "Z:\\\\avifil32-test.avi", kOfCreate | kOfReadWrite,
                          nullptr) == kOk &&
            file != nullptr,
        "avifil32 create AVI file");
  if (!file) return;
  avi_sinfo_a vsi{};
  vsi.fcc_type = kVids;
  vsi.fcc_handler = 0;
  vsi.scale = 1;
  vsi.rate = 30;
  vsi.start = 0;
  vsi.length = 0;
  vsi.right = 2;
  vsi.bottom = 2;
  void* stream = nullptr;
  check(avi_AVIFileCreateStreamA(file, &stream, &vsi) == kOk && stream != nullptr,
        "avifil32 create video stream");
  if (!stream) {
    avi_AVIFileRelease(file);
    return;
  }
  avi_bih bih{};
  bih.size = 40;
  bih.width = 2;
  bih.height = 2;
  bih.planes = 1;
  bih.bit_count = 24;
  bih.compression = 0;  // BI_RGB
  bih.size_image = 16;
  check(avi_AVIStreamSetFormat(stream, 0, &bih, 40) == kOk,
        "avifil32 set video format");
  u8 frame0[16], frame1[16], frame2[16];
  memset(frame0, 0x11, sizeof(frame0));
  memset(frame1, 0x22, sizeof(frame1));
  memset(frame2, 0x33, sizeof(frame2));
  i32 sw = 0, bw = 0;
  check(avi_AVIStreamWrite(stream, 0, 1, frame0, 16, kKeyFrame, &sw, &bw) == kOk &&
            sw == 1 && bw == 16,
        "avifil32 write keyframe");
  check(avi_AVIStreamWrite(stream, 1, 1, frame1, 16, 0, &sw, &bw) == kOk && sw == 1,
        "avifil32 write frame 1");
  check(avi_AVIStreamWrite(stream, 2, 1, frame2, 16, 0, &sw, &bw) == kOk && sw == 1,
        "avifil32 write frame 2");
  check(avi_AVIStreamLength(stream) == 3 && avi_AVIStreamStart(stream) == 0,
        "avifil32 video stream length 3 start 0");
  check(avi_AVIStreamSampleToTime(stream, 30) == 100,
        "avifil32 SampleToTime clamps sample 30 to 3-frame end (100ms)");
  check(avi_AVIStreamTimeToSample(stream, 1000) == 3,
        "avifil32 TimeToSample clamps 1000ms to 3-frame end");
  // AVISaveOptionsFree really frees.
  avi_comp_opt opt{};
  opt.fcc_type = kVids;
  opt.fcc_handler = 0;
  opt.flags = 8;  // AVICOMPRESSF_VALID
  opt.format = malloc(16);
  opt.format_size = 16;
  opt.parms = malloc(8);
  opt.parms_size = 8;
  void* opts[1] = {&opt};
  check(avi_AVISaveOptionsFree(1, opts) == kOk && opt.format == nullptr &&
            opt.parms == nullptr && (opt.flags & 8) == 0,
        "avifil32 AVISaveOptionsFree frees format+parms and clears VALID");
  check(avi_AVISaveOptions(nullptr, 0, 0, nullptr, nullptr) == 0,
        "avifil32 AVISaveOptions returns FALSE (no UI on console)");
  // AVIMakeCompressedStream: DIB passthrough vs unknown handler.
  void* comp = nullptr;
  avi_comp_opt dib{};
  dib.fcc_type = kVids;
  dib.fcc_handler = 0;
  check(avi_AVIMakeCompressedStream(&comp, stream, &dib, nullptr) == kOk &&
            comp == stream,
        "avifil32 AVIMakeCompressedStream DIB passthrough");
  if (comp) avi_AVIStreamRelease(comp);
  avi_comp_opt divx{};
  divx.fcc_type = kVids;
  divx.fcc_handler = 0x58564944u;  // 'DIVX'
  check(avi_AVIMakeCompressedStream(&comp, stream, &divx, nullptr) == kUnsupported &&
            comp == nullptr,
        "avifil32 AVIMakeCompressedStream unknown handler -> UNSUPPORTED");
  void* standalone = stream;
  check(avi_AVIStreamCreate(&standalone, 0, 0, nullptr) == kUnsupported &&
            standalone == nullptr,
        "avifil32 AVIStreamCreate -> UNSUPPORTED");
  // Release triggers SaveFile (dirty).
  check(avi_AVIStreamRelease(stream) == 0, "avifil32 stream release drops to 0");
  check(avi_AVIFileRelease(file) == 0,
        "avifil32 file release drops to 0 (saves)");

  // ---- reopen and verify the round-trip ----
  file = nullptr;
  check(avi_AVIFileOpenA(&file, "Z:\\\\avifil32-test.avi", 0, nullptr) == kOk &&
            file != nullptr,
        "avifil32 reopen written AVI");
  if (!file) return;
  avi_finfo_a fi{};
  check(avi_AVIFileInfoA(file, &fi, (i32)sizeof(fi)) == kOk && fi.streams == 1 &&
            fi.width == 2 && fi.height == 2,
        "avifil32 file info: 1 stream, 2x2");
  void* vs = nullptr;
  check(avi_AVIFileGetStream(file, &vs, kVids, 0) == kOk && vs != nullptr,
        "avifil32 get video stream");
  void* no = nullptr;
  check(avi_AVIFileGetStream(file, &no, kAuds, 0) == kNoData && no == nullptr,
        "avifil32 get missing audio stream -> NODATA");
  if (!vs) {
    avi_AVIFileRelease(file);
    return;
  }
  avi_sinfo_a si{};
  check(avi_AVIStreamInfoA(vs, &si, (i32)sizeof(si)) == kOk && si.length == 3 &&
            si.rate == 30 && si.scale == 1,
        "avifil32 stream info: length 3, 30fps");
  avi_bih rf{};
  i32 rfsize = (i32)sizeof(rf);
  check(avi_AVIStreamReadFormat(vs, 0, &rf, &rfsize) == kOk && rfsize == 40 &&
            rf.width == 2 && rf.height == 2 && rf.bit_count == 24,
        "avifil32 read format round-trips");
  u8 buf[16] = {};
  i32 br = 0, sr = 0;
  check(avi_AVIStreamRead(vs, 1, 1, buf, 16, &br, &sr) == kOk && br == 16 &&
            sr == 1 && memcmp(buf, frame1, 16) == 0,
        "avifil32 read frame 1 bytes match");
  check(avi_AVIStreamFindSample(vs, 0, 0x1 | 0x10) == 0,
        "avifil32 FindSample keyframe at 0");
  check(avi_AVIStreamFindSample(vs, 1, 0x1 | 0x20) == 1,
        "avifil32 FindSample any at 1");
  check(avi_AVIStreamFindSample(vs, 0, 0x1000) == 16,
        "avifil32 FindSample length of frame 0 is 16");
  void* pg = avi_AVIStreamGetFrameOpen(vs, nullptr);
  check(pg != nullptr, "avifil32 GetFrameOpen on BI_RGB succeeds");
  if (pg) {
    void* fr = avi_AVIStreamGetFrame(pg, 1);
    check(fr != nullptr && memcmp((u8*)fr + 40, frame1, 16) == 0,
          "avifil32 GetFrame(1) returns frame 1 pixels");
    void* fr0 = avi_AVIStreamGetFrame(pg, 0);
    check(fr0 != nullptr && memcmp((u8*)fr0 + 40, frame0, 16) == 0,
          "avifil32 GetFrame(0) returns frame 0 pixels");
    check(avi_AVIStreamGetFrameClose(pg) == kOk, "avifil32 GetFrameClose ok");
  }
  void* ofs = nullptr;
  check(avi_AVIStreamOpenFromFileA(&ofs, "Z:\\\\avifil32-test.avi", kVids, 0, 0,
                                   nullptr) == kOk &&
            ofs != nullptr,
        "avifil32 AVIStreamOpenFromFileA opens video stream");
  if (ofs) avi_AVIStreamRelease(ofs);
  void* tmp = nullptr;
  void* streams[1] = {vs};
  check(avi_AVIMakeFileFromStreams(&tmp, 1, streams) == kOk && tmp != nullptr,
        "avifil32 AVIMakeFileFromStreams ok");
  if (tmp) {
    avi_finfo_a tfi{};
    check(avi_AVIFileInfoA(tmp, &tfi, (i32)sizeof(tfi)) == kOk && tfi.streams == 1,
          "avifil32 tmpfile info: 1 stream");
    avi_AVIFileRelease(tmp);
  }
  avi_AVIStreamRelease(vs);
  avi_AVIFileRelease(file);

  // ---- compressed video: GetFrameOpen must fail honestly ----
  file = nullptr;
  check(avi_AVIFileOpenA(&file, "Z:\\\\avifil32-comp.avi", kOfCreate | kOfReadWrite,
                          nullptr) == kOk &&
            file != nullptr,
        "avifil32 create compressed-video AVI");
  if (file) {
    avi_sinfo_a csi{};
    csi.fcc_type = kVids;
    csi.scale = 1;
    csi.rate = 30;
    void* cs = nullptr;
    check(avi_AVIFileCreateStreamA(file, &cs, &csi) == kOk && cs != nullptr,
          "avifil32 create compressed video stream");
    if (cs) {
      avi_bih cbih{};
      cbih.size = 40;
      cbih.width = 2;
      cbih.height = 2;
      cbih.planes = 1;
      cbih.bit_count = 24;
      cbih.compression = 0x47504A4Du;  // 'MJPG'
      cbih.size_image = 16;
      check(avi_AVIStreamSetFormat(cs, 0, &cbih, 40) == kOk,
            "avifil32 set compressed format");
      u8 cframe[16];
      memset(cframe, 0x44, sizeof(cframe));
      check(avi_AVIStreamWrite(cs, 0, 1, cframe, 16, kKeyFrame, &sw, &bw) == kOk,
            "avifil32 write compressed frame");
      avi_AVIStreamRelease(cs);
    }
    avi_AVIFileRelease(file);
    file = nullptr;
    check(avi_AVIFileOpenA(&file, "Z:\\\\avifil32-comp.avi", 0, nullptr) == kOk &&
              file != nullptr,
          "avifil32 reopen compressed AVI");
    if (file) {
      void* cvs = nullptr;
      check(avi_AVIFileGetStream(file, &cvs, kVids, 0) == kOk && cvs != nullptr,
            "avifil32 get compressed video stream");
      if (cvs) {
        check(avi_AVIStreamGetFrameOpen(cvs, nullptr) == nullptr,
              "avifil32 GetFrameOpen on compressed video -> NULL (no codec)");
        avi_AVIStreamRelease(cvs);
      }
      avi_AVIFileRelease(file);
    }
  }

  // ---- audio stream round-trip (fixed sample size) ----
  file = nullptr;
  check(avi_AVIFileOpenA(&file, "Z:\\\\avifil32-audio.avi", kOfCreate | kOfReadWrite,
                          nullptr) == kOk &&
            file != nullptr,
        "avifil32 create audio AVI");
  if (file) {
    avi_sinfo_a asi{};
    asi.fcc_type = kAuds;
    asi.scale = 1;
    asi.rate = 8000;
    asi.sample_size = 2;
    void* as = nullptr;
    check(avi_AVIFileCreateStreamA(file, &as, &asi) == kOk && as != nullptr,
          "avifil32 create audio stream");
    if (as) {
      avi_wfx wfx{};
      wfx.format_tag = 1;
      wfx.channels = 1;
      wfx.samples_per_sec = 8000;
      wfx.avg_bytes_per_sec = 16000;
      wfx.block_align = 2;
      wfx.bits_per_sample = 16;
      wfx.size = 0;
      check(avi_AVIStreamSetFormat(as, 0, &wfx, 18) == kOk,
            "avifil32 set audio format");
      u8 ablock[8] = {1, 0, 2, 0, 3, 0, 4, 0};
      check(avi_AVIStreamWrite(as, 0, 4, ablock, 8, 0, &sw, &bw) == kOk && sw == 4,
            "avifil32 write audio block (4 samples)");
      check(avi_AVIStreamWrite(as, 4, 4, ablock, 8, 0, &sw, &bw) == kOk && sw == 4,
            "avifil32 append audio block (4 samples)");
      check(avi_AVIStreamLength(as) == 8, "avifil32 audio stream length 8 samples");
      check(avi_AVIStreamSampleToTime(as, 8000) == 1,
            "avifil32 audio SampleToTime clamps to 8-sample end (1ms)");
      check(avi_AVIStreamTimeToSample(as, 500) == 8,
            "avifil32 audio TimeToSample clamps 500ms to 8-sample end");
      avi_AVIStreamRelease(as);
    }
    avi_AVIFileRelease(file);
    file = nullptr;
    check(avi_AVIFileOpenA(&file, "Z:\\\\avifil32-audio.avi", 0, nullptr) == kOk &&
              file != nullptr,
          "avifil32 reopen audio AVI");
    if (file) {
      void* avs = nullptr;
      check(avi_AVIFileGetStream(file, &avs, kAuds, 0) == kOk && avs != nullptr,
            "avifil32 get audio stream");
      if (avs) {
        u8 abuf[16] = {};
        check(avi_AVIStreamRead(avs, 0, 8, abuf, 16, &br, &sr) == kOk && br == 16 &&
                  sr == 8 && abuf[0] == 1 && abuf[2] == 2 && abuf[4] == 3 &&
                  abuf[6] == 4 && abuf[8] == 1,
              "avifil32 read audio samples round-trip");
        avi_AVIStreamRelease(avs);
      }
      avi_AVIFileRelease(file);
    }
  }

  std::filesystem::remove("avifil32-test.avi");
  std::filesystem::remove("avifil32-audio.avi");
  std::filesystem::remove("avifil32-comp.avi");
}

// ---- wine-net: WinINet / WinHTTP / dnsapi / iphlpapi / wsock32 ----------
// Regression tests for the Wine networking port. Every check here FAILS on
// the old code (stubs / missing ordinals / NXDOMAIN-always) and PASSES on
// the new code. Live HTTP uses a loopback server thread (Linux only); the
// offline checks (URL parsing, DNS validation, interface LUIDs, ordinal
// resolution) run on both platforms.
#if !defined(_WIN32)
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace {

// Guest ABI layouts used by the net tests (mirrors the bridge structs).
struct net_test_hostent {
  char* h_name;
  char** h_aliases;
  i16 h_addrtype;
  i16 h_length;
  u32 _pad;
  char** h_addr_list;
};
struct net_test_servent {
  char* s_name;
  char** s_aliases;
  i16 s_port;
  i16 _pad;
  char* s_proto;
};
struct net_test_protoent {
  char* p_name;
  char** p_aliases;
  i16 p_proto;
  i16 _pad[3];
};
struct net_test_dns_record {
  void* next;
  u16* name;
  u16 type;
  u16 data_len;
  u32 flags;
  u32 ttl;
  u32 reserved;
  u8 data[16];
};
struct net_test_url_comp_a {
  u32 dwStructSize;
  char* lpszScheme;
  u32 dwSchemeLength;
  u32 nScheme;
  char* lpszHostName;
  u32 dwHostNameLength;
  u16 nPort;
  u16 _pad0;
  char* lpszUserName;
  u32 dwUserNameLength;
  char* lpszPassword;
  u32 dwPasswordLength;
  char* lpszUrlPath;
  u32 dwUrlPathLength;
  char* lpszExtraInfo;
  u32 dwExtraInfoLength;
};
struct net_test_url_comp_w {
  u32 dwStructSize;
  u16* lpszScheme;
  u32 dwSchemeLength;
  u32 nScheme;
  u16* lpszHostName;
  u32 dwHostNameLength;
  u16 nPort;
  u16 _pad0;
  u16* lpszUserName;
  u32 dwUserNameLength;
  u16* lpszPassword;
  u32 dwPasswordLength;
  u16* lpszUrlPath;
  u32 dwUrlPathLength;
  u16* lpszExtraInfo;
  u32 dwExtraInfoLength;
};

#if !defined(_WIN32)
// Minimal loopback HTTP server for the live tests: serves a fixed 200
// response ("Hello, Tiramisu!") to 4 connections, then exits.
// (wininet: HttpSendRequest + InternetOpenUrl + CheckConnection probe;
//  winhttp: WinHttpSendRequest.)
struct net_test_http_server {
  int listen_fd = -1;
  int port = 0;
  std::atomic<int> served{0};
};

void net_test_http_serve(net_test_http_server* srv) {
  const char* resp =
      "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 16\r\n"
      "Connection: close\r\n\r\nHello, Tiramisu!";
  while (srv->served.load() < 4) {
    fd_set set;
    FD_ZERO(&set);
    FD_SET(srv->listen_fd, &set);
    struct timeval tv;
    tv.tv_sec = 5;
    tv.tv_usec = 0;
    int r = select(srv->listen_fd + 1, &set, nullptr, nullptr, &tv);
    if (r <= 0) break;
    int c = accept(srv->listen_fd, nullptr, nullptr);
    if (c < 0) break;
    char buf[4096];
    struct timeval rtv;
    rtv.tv_sec = 5;
    rtv.tv_usec = 0;
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
    size_t got = 0;
    while (got < sizeof(buf) - 1) {
      ssize_t n = recv(c, buf + got, sizeof(buf) - 1 - got, 0);
      if (n <= 0) break;
      got += (size_t)n;
      buf[got] = 0;
      if (strstr(buf, "\r\n\r\n")) break;
    }
    size_t sent = 0;
    size_t rlen = strlen(resp);
    while (sent < rlen) {
      ssize_t n = send(c, resp + sent, rlen - sent, MSG_NOSIGNAL);
      if (n <= 0) break;
      sent += (size_t)n;
    }
    close(c);
    srv->served.fetch_add(1);
  }
  close(srv->listen_fd);
  srv->listen_fd = -1;
}

int net_test_http_start(net_test_http_server* srv) {
  srv->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
  if (srv->listen_fd < 0) return 0;
  int one = 1;
  setsockopt(srv->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (bind(srv->listen_fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
    close(srv->listen_fd);
    srv->listen_fd = -1;
    return 0;
  }
  if (listen(srv->listen_fd, 4) != 0) {
    close(srv->listen_fd);
    srv->listen_fd = -1;
    return 0;
  }
  socklen_t alen = sizeof(addr);
  if (getsockname(srv->listen_fd, (struct sockaddr*)&addr, &alen) != 0) {
    close(srv->listen_fd);
    srv->listen_fd = -1;
    return 0;
  }
  srv->port = ntohs(addr.sin_port);
  return 1;
}
#endif  // !defined(_WIN32)

}  // namespace

static void test_net_bridges() {
  // Exercise the public transport boundary without sending a packet.
  for (const char* raw : {"GET / HTTP/1.1\r\n", "GET / HTTP/1.1\r\nbad\r\n\r\n",
                          "GET / HTTP/1.1\r\nKey: a\nb\r\n\r\n"}) {
    int err = 0;
    check(!trt_http_open_tls("example.invalid", 443, 1, raw, (u32)strlen(raw), 50, &err) &&
          err == TRT_HTTP_E_INVALID_URL && trt_http_last_error() == err,
          "malformed HTTPS request rejected with matching thread error");
  }
#ifndef _WIN32
  const char secure[] = "GET / HTTP/1.1\r\nHost: example.invalid\r\n\r\n";
  check(!trt_http_open_tls("example.invalid",443,1,secure,sizeof(secure)-1,50,nullptr) &&
        trt_http_last_error() == TRT_HTTP_E_TLS, "no plaintext fallback when TLS unavailable");
#endif
  trt_bridge_register_wininet();
  trt_bridge_register_winhttp();
  trt_bridge_register_iphlpapi();
  trt_bridge_register_ws2();

  // ---- URL parsing (transport, offline) ----
  {
    struct trt_url_parts p;
    check(trt_url_crack("http://Example.COM:80/a/../b?x=1", &p) == 0 &&
              strcmp(p.scheme, "http") == 0 &&
              strcmp(p.host, "example.com") == 0 && p.port == 80 &&
              strcmp(p.path, "/a/../b?x=1") == 0,
          "net: trt_url_crack parses scheme/host/port/path");
    char canon[256];
    check(trt_url_canonicalize("HTTP://EXAMPLE.com:80/a/../b", canon,
                               sizeof(canon)) == 0 &&
              strcmp(canon, "http://example.com/b") == 0,
          "net: trt_url_canonicalize lowercases + resolves .. + drops port");
    check(trt_url_crack("https://example.com/", &p) == 0 && p.is_https &&
              p.port == 443,
          "net: trt_url_crack https defaults to 443");
    check(trt_url_crack("not a url", &p) != 0,
          "net: trt_url_crack rejects a schemeless string");
    check(trt_url_crack("http://", &p) != 0,
          "net: trt_url_crack rejects an empty host");
  }

  // ---- wininet URL verbs (offline, resolved through the registry) ----
  {
    using CrackA = i32(TRT_GUEST_ABI*)(const char*, u32, u32, void*);
    using CanonA = i32(TRT_GUEST_ABI*)(const char*, char*, u32*, u32);
    auto crack = resolve_fn<CrackA>("wininet.dll", "InternetCrackUrlA");
    auto canon = resolve_fn<CanonA>("wininet.dll", "InternetCanonicalizeUrlA");
    check(crack && canon, "net: wininet URL verbs resolve");
    if (crack) {
      char scheme[16], host[64], user[32], pass[32], path[64], extra[64];
      net_test_url_comp_a comp{};
      comp.dwStructSize = (u32)sizeof(comp);
      comp.lpszScheme = scheme;
      comp.dwSchemeLength = sizeof(scheme);
      comp.lpszHostName = host;
      comp.dwHostNameLength = sizeof(host);
      comp.lpszUserName = user;
      comp.dwUserNameLength = sizeof(user);
      comp.lpszPassword = pass;
      comp.dwPasswordLength = sizeof(pass);
      comp.lpszUrlPath = path;
      comp.dwUrlPathLength = sizeof(path);
      comp.lpszExtraInfo = extra;
      comp.dwExtraInfoLength = sizeof(extra);
      check(crack("http://example.com:8080/a/b?x=1", 0, 0, &comp) &&
                comp.nScheme == 3 && comp.nPort == 8080 &&
                strcmp(host, "example.com") == 0 &&
                strcmp(path, "/a/b") == 0 && strcmp(extra, "?x=1") == 0,
            "net: InternetCrackUrlA parses a real URL");
      check(!crack("http://", 0, 0, &comp),
            "net: InternetCrackUrlA rejects an empty host");
    }
    if (canon) {
      char out[256];
      u32 olen = sizeof(out);
      check(canon("HTTP://EXAMPLE.com:80/a/../b", out, &olen, 0) &&
                strcmp(out, "http://example.com/b") == 0,
            "net: InternetCanonicalizeUrlA normalises a URL");
    }
  }

  // ---- dnsapi: real DNS for localhost, honest errors otherwise ----
  {
    using QueryA = u32(TRT_GUEST_ABI*)(const char*, u16, u32, void*, void**,
                                       void*);
    using ValidateA = u32(TRT_GUEST_ABI*)(const char*, u32);
    using FreeFn = void(TRT_GUEST_ABI*)(void*, u32);
    auto query = resolve_fn<QueryA>("dnsapi.dll", "DnsQuery_A");
    auto validate = resolve_fn<ValidateA>("dnsapi.dll", "DnsValidateName_A");
    auto dfree = resolve_fn<FreeFn>("dnsapi.dll", "DnsFree");
    check(query && validate && dfree, "net: dnsapi functions resolve");
    if (query && dfree) {
      void* results = nullptr;
      u32 st = query("localhost", 1, 0, nullptr, &results, nullptr);
      check(st == 0 && results != nullptr,
            "net: DnsQuery_A localhost type A succeeds");
      if (st == 0 && results) {
        auto* rec = (net_test_dns_record*)results;
        u32 ip = 0;
        memcpy(&ip, rec->data, 4);
        check(rec->type == 1 && ip == 0x0100007Fu,
              "net: DnsQuery_A localhost returns 127.0.0.1");
        dfree(results, 1);
      }
      void* bad = nullptr;
      check(query("definitely-not-a-real-host-xyz123.invalid", 1, 0, nullptr,
                  &bad, nullptr) == 9003u &&
                bad == nullptr,
            "net: DnsQuery_A unknown host returns 9003 (NXDOMAIN)");
      void* mx = nullptr;
      check(query("localhost", 15, 0, nullptr, &mx, nullptr) == 9004u,
            "net: DnsQuery_A MX returns 9004 (not implemented)");
    }
    if (validate) {
      check(validate("example.com", 0) == 0,
            "net: DnsValidateName_A accepts a valid name");
      check(validate("bad name!", 0) == 9560u,
            "net: DnsValidateName_A rejects an invalid name");
      check(validate("", 0) == 123u,
            "net: DnsValidateName_A rejects an empty name");
    }
  }

  // ---- iphlpapi: loopback interface surface ----
  {
    using IdxToLuid = u32(TRT_GUEST_ABI*)(u32, u64*);
    using LuidToIdx = u32(TRT_GUEST_ABI*)(const u64*, u32*);
    using LuidToNameW = u32(TRT_GUEST_ABI*)(const u64*, u16*, u32);
    using IfEntry2 = u32(TRT_GUEST_ABI*)(void*);
    using IfTable2Ex = u32(TRT_GUEST_ABI*)(u32, void**);
    using FreeMib = void(TRT_GUEST_ABI*)(void*);
    using BestIf = u32(TRT_GUEST_ABI*)(u32, u32*);
    using FwdTable = u32(TRT_GUEST_ABI*)(void*, u32*, int);
    using ExtTcp = u32(TRT_GUEST_ABI*)(void*, u32*, int, u32, u32, u32);
    auto idx2luid =
        resolve_fn<IdxToLuid>("iphlpapi.dll", "ConvertInterfaceIndexToLuid");
    auto luid2idx =
        resolve_fn<LuidToIdx>("iphlpapi.dll", "ConvertInterfaceLuidToIndex");
    auto luid2name =
        resolve_fn<LuidToNameW>("iphlpapi.dll", "ConvertInterfaceLuidToNameW");
    auto ifentry2 = resolve_fn<IfEntry2>("iphlpapi.dll", "GetIfEntry2");
    auto iftable2ex = resolve_fn<IfTable2Ex>("iphlpapi.dll", "GetIfTable2Ex");
    auto freemib = resolve_fn<FreeMib>("iphlpapi.dll", "FreeMibTable");
    auto bestif = resolve_fn<BestIf>("iphlpapi.dll", "GetBestInterface");
    auto fwd = resolve_fn<FwdTable>("iphlpapi.dll", "GetIpForwardTable");
    auto exttcp = resolve_fn<ExtTcp>("iphlpapi.dll", "GetExtendedTcpTable");
    check(idx2luid && luid2idx && luid2name && ifentry2 && iftable2ex &&
              freemib && bestif && fwd && exttcp,
          "net: iphlpapi gap functions resolve");
    u64 luid = 0;
    if (idx2luid) {
      check(idx2luid(1, &luid) == 0 && luid != 0,
            "net: ConvertInterfaceIndexToLuid(1) returns a LUID");
      check(idx2luid(99, &luid) == 2u,
            "net: ConvertInterfaceIndexToLuid(99) returns NOT_FOUND");
    }
    if (idx2luid && luid2idx && luid != 0) {
      u32 idx = 0;
      check(luid2idx(&luid, &idx) == 0 && idx == 1,
            "net: ConvertInterfaceLuidToIndex round-trips to 1");
    }
    if (luid2name && luid != 0) {
      u16 name[64] = {0};
      check(luid2name(&luid, name, 64) == 0 && name[0] == 'L' &&
                name[1] == 'o',
            "net: ConvertInterfaceLuidToNameW returns Loopback");
    }
    if (ifentry2) {
      // MIB_IF_ROW2 is 1352 bytes; index at offset 8, mtu at 1124, type 1128.
      u8 row[1352];
      memset(row, 0, sizeof(row));
      *(u32*)(row + 8) = 1;
      check(ifentry2(row) == 0 && *(u32*)(row + 1128) == 24u &&
                *(u32*)(row + 1124) == 65536u,
            "net: GetIfEntry2 returns the loopback row (type 24, mtu 65536)");
      memset(row, 0, sizeof(row));
      *(u32*)(row + 8) = 99;
      check(ifentry2(row) == 232u,
            "net: GetIfEntry2(99) returns NO_DATA");
    }
    if (iftable2ex && freemib) {
      void* table = nullptr;
      check(iftable2ex(0, &table) == 0 && table != nullptr &&
                *(u32*)table == 1u,
            "net: GetIfTable2Ex returns 1 entry");
      if (table) freemib(table);
    }
    if (bestif) {
      u32 best = 0;
      check(bestif(0x0100007Fu, &best) == 0 && best == 1,
            "net: GetBestInterface returns loopback index 1");
    }
    if (fwd) {
      u8 table[64];
      u32 size = sizeof(table);
      check(fwd(table, &size, 0) == 0 && *(u32*)table == 1u,
            "net: GetIpForwardTable returns the default route");
    }
    if (exttcp) {
      check(exttcp(nullptr, nullptr, 0, 0, 0, 0) == 50u,
            "net: GetExtendedTcpTable returns NOT_SUPPORTED honestly");
    }
  }

  // ---- wsock32: ordinals that were missing on the console ----
  {
    using GetHostByName = void*(TRT_GUEST_ABI*)(const char*);
    using GetHostName = i32(TRT_GUEST_ABI*)(char*, i32);
    using GetServByName = void*(TRT_GUEST_ABI*)(const char*, const char*);
    using GetProtoByNumber = void*(TRT_GUEST_ABI*)(i32);
    using AsyncSelect = i32(TRT_GUEST_ABI*)(u64, void*, u32, i32);
    using DnExpand = i32(TRT_GUEST_ABI*)(const u8*, const u8*, const u8*,
                                         char*, i32);
    using GetLastErr = i32(TRT_GUEST_ABI*)(void);
    auto byname = resolve_fn<GetHostByName>("wsock32.dll", "#52");
    auto hostname = resolve_fn<GetHostName>("wsock32.dll", "#57");
    auto accept_ex = resolve_fn<void*>("wsock32.dll", "#1141");
    auto get_accept_addrs = resolve_fn<void*>("wsock32.dll", "#1142");
    auto async_sel = resolve_fn<AsyncSelect>("wsock32.dll", "#101");
    auto wep = resolve_fn<void*>("wsock32.dll", "#500");
    auto recv_ex = resolve_fn<void*>("wsock32.dll", "#1107");
    auto transmit = resolve_fn<void*>("wsock32.dll", "#1140");
    auto serv_by_name = resolve_fn<GetServByName>("wsock32.dll", "getservbyname");
    auto proto_by_num =
        resolve_fn<GetProtoByNumber>("wsock32.dll", "getprotobynumber");
    auto dn_expand = resolve_fn<DnExpand>("wsock32.dll", "dn_expand");
    auto get_last_err = resolve_fn<GetLastErr>("wsock32.dll", "WSAGetLastError");
    check(byname && hostname && accept_ex && get_accept_addrs && async_sel &&
              wep && recv_ex && transmit && serv_by_name && proto_by_num &&
              dn_expand && get_last_err,
          "net: wsock32 ordinals #52/#57/#101/#500/#1107/#1140/#1141/#1142 + "
          "named getservbyname/getprotobynumber/dn_expand resolve");
    if (byname) {
      auto* he = (net_test_hostent*)byname("localhost");
      check(he && he->h_addrtype == 2 && he->h_addr_list &&
                he->h_addr_list[0] &&
                memcmp(he->h_addr_list[0], "\x7f\x00\x00\x01", 4) == 0,
            "net: gethostbyname(localhost) returns 127.0.0.1");
    }
    if (hostname) {
      char name[128] = {0};
      check(hostname(name, sizeof(name)) == 0 && name[0] != 0,
            "net: gethostname returns a name");
    }
    if (serv_by_name) {
      auto* se = (net_test_servent*)serv_by_name("http", "tcp");
      check(se && se->s_port == htons(80),
            "net: getservbyname(http,tcp) returns port 80");
      check(serv_by_name("no-such-service-xyz", "tcp") == nullptr,
            "net: getservbyname(unknown) returns NULL honestly");
    }
    if (proto_by_num) {
      auto* pe = (net_test_protoent*)proto_by_num(6);
      check(pe && pe->p_proto == 6 && strcmp(pe->p_name, "tcp") == 0,
            "net: getprotobynumber(6) returns tcp");
    }
    if (async_sel && get_last_err) {
      check(async_sel(0, nullptr, 0, 0) == -1 && get_last_err() == 10045,
            "net: WSAAsyncSelect returns SOCKET_ERROR + WSAEOPNOTSUPP");
    }
    if (dn_expand) {
      // Message: [3]www[7]example[3]com[0], then a pointer to offset 0.
      u8 msg[64] = {3, 'w', 'w', 'w', 7, 'e', 'x', 'a', 'm', 'p',
                    'l', 'e', 3, 'c', 'o', 'm', 0, 0xC0, 0x00};
      char out[64] = {0};
      i32 n = dn_expand(msg, msg + sizeof(msg), msg, out, sizeof(out));
      check(n == 17 && strcmp(out, "www.example.com") == 0,
            "net: dn_expand expands labels + compression pointers");
      i32 n2 = dn_expand(msg, msg + sizeof(msg), msg + 17, out, sizeof(out));
      check(n2 == 2 && strcmp(out, "www.example.com") == 0,
            "net: dn_expand follows a compression pointer");
    }
  }

#if !defined(_WIN32)
  // ---- live HTTP (loopback server): wininet + winhttp ----
  {
    net_test_http_server srv;
    std::thread srv_thread;
    int have_server = net_test_http_start(&srv);
    check(have_server, "net: loopback HTTP server starts");
    if (have_server) srv_thread = std::thread(net_test_http_serve, &srv);

    // wininet: Open -> Connect -> OpenRequest -> Send -> Query -> Read.
    {
      using OpenA = void*(TRT_GUEST_ABI*)(const char*, u32, const char*,
                                          const char*, u32);
      using ConnectA = void*(TRT_GUEST_ABI*)(void*, const char*, u16,
                                             const char*, const char*, u32,
                                             u32, uintptr_t);
      using OpenReqA = void*(TRT_GUEST_ABI*)(void*, const char*, const char*,
                                             const char*, const char*,
                                             const char**, u32, uintptr_t);
      using SendA = i32(TRT_GUEST_ABI*)(void*, const char*, u32, void*, u32);
      using QueryA = i32(TRT_GUEST_ABI*)(void*, u32, void*, u32*, u32*);
      using ReadF = i32(TRT_GUEST_ABI*)(void*, void*, u32, u32*);
      using CloseH = i32(TRT_GUEST_ABI*)(void*);
      using OpenUrlA = void*(TRT_GUEST_ABI*)(void*, const char*, const char*,
                                             u32, u32, uintptr_t);
      using CheckConn = i32(TRT_GUEST_ABI*)(const char*, u32, u32);
      auto open_a = resolve_fn<OpenA>("wininet.dll", "InternetOpenA");
      auto connect_a = resolve_fn<ConnectA>("wininet.dll", "InternetConnectA");
      auto open_req = resolve_fn<OpenReqA>("wininet.dll", "HttpOpenRequestA");
      auto send_a = resolve_fn<SendA>("wininet.dll", "HttpSendRequestA");
      auto query_a = resolve_fn<QueryA>("wininet.dll", "HttpQueryInfoA");
      auto read_f = resolve_fn<ReadF>("wininet.dll", "InternetReadFile");
      auto close_h = resolve_fn<CloseH>("wininet.dll", "InternetCloseHandle");
      auto open_url = resolve_fn<OpenUrlA>("wininet.dll", "InternetOpenUrlA");
      auto check_conn =
          resolve_fn<CheckConn>("wininet.dll", "InternetCheckConnectionA");
      check(open_a && connect_a && open_req && send_a && query_a && read_f &&
                close_h && open_url && check_conn,
            "net: wininet live functions resolve");
      if (open_a && connect_a && open_req && send_a && query_a && read_f &&
          close_h) {
        void* h = open_a("TiramisuTest/1.0", 1, nullptr, nullptr, 0);
        check(h != nullptr, "net: wininet InternetOpenA returns a handle");
        void* conn = h ? connect_a(h, "127.0.0.1", (u16)srv.port, nullptr,
                                    nullptr, 3, 0, 0)
                       : nullptr;
        check(conn != nullptr, "net: wininet InternetConnectA returns a handle");
        void* req = conn ? open_req(conn, "GET", "/hello", nullptr, nullptr,
                                    nullptr, 0, 0)
                         : nullptr;
        check(req != nullptr, "net: wininet HttpOpenRequestA returns a handle");
        check(req && send_a(req, nullptr, 0, nullptr, 0),
              "net: wininet HttpSendRequestA succeeds to loopback");
        if (req && query_a) {
          u32 status = 0;
          u32 qlen = 4;
          check(query_a(req, 19u | 0x20000000u, &status, &qlen, nullptr) &&
                    status == 200,
                "net: wininet HttpQueryInfoA STATUS_CODE is 200");
        }
        if (req && read_f) {
          char body[64] = {0};
          u32 total = 0;
          while (total < sizeof(body) - 1) {
            u32 n = 0;
            if (!read_f(req, body + total, (u32)(sizeof(body) - 1 - total),
                        &n) ||
                n == 0)
              break;
            total += n;
          }
          body[total] = 0;
          check(total == 16 && strcmp(body, "Hello, Tiramisu!") == 0,
                "net: wininet InternetReadFile returns the real body");
        }
        if (req) close_h(req);
        if (conn) close_h(conn);
        if (h) close_h(h);
        // Negative: closed port fails honestly.
        void* h2 = open_a("TiramisuTest/1.0", 1, nullptr, nullptr, 0);
        void* c2 = h2 ? connect_a(h2, "127.0.0.1", (u16)(srv.port + 1),
                                  nullptr, nullptr, 3, 0, 0)
                      : nullptr;
        void* r2 = c2 ? open_req(c2, "GET", "/hello", nullptr, nullptr,
                                 nullptr, 0, 0)
                      : nullptr;
        check(r2 && !send_a(r2, nullptr, 0, nullptr, 0),
              "net: wininet HttpSendRequestA to a closed port fails honestly");
        if (r2) close_h(r2);
        if (c2) close_h(c2);
        if (h2) close_h(h2);
        // HTTPS: honest TLS error, no fake success.
        void* h3 = open_a("TiramisuTest/1.0", 1, nullptr, nullptr, 0);
        void* u3 = h3 ? open_url(h3, "https://127.0.0.1:443/hello", nullptr,
                                 0, 0, 0)
                      : nullptr;
        check(u3 == nullptr,
              "net: wininet InternetOpenUrlA https fails honestly (no TLS)");
        if (h3) close_h(h3);
        // InternetOpenUrl (plain HTTP) + CheckConnection on loopback.
        void* h4 = open_a("TiramisuTest/1.0", 1, nullptr, nullptr, 0);
        char url[128];
        snprintf(url, sizeof(url), "http://127.0.0.1:%d/hello", srv.port);
        void* u4 = h4 ? open_url(h4, url, nullptr, 0, 0, 0) : nullptr;
        check(u4 != nullptr, "net: wininet InternetOpenUrlA returns a handle");
        if (u4 && read_f) {
          char body[64] = {0};
          u32 total = 0;
          while (total < sizeof(body) - 1) {
            u32 n = 0;
            if (!read_f(u4, body + total, (u32)(sizeof(body) - 1 - total),
                        &n) ||
                n == 0)
              break;
            total += n;
          }
          body[total] = 0;
          check(total == 16 && strcmp(body, "Hello, Tiramisu!") == 0,
                "net: wininet InternetOpenUrlA body reads the real bytes");
          close_h(u4);
        }
        if (h4) close_h(h4);
        if (check_conn)
          check(check_conn(url, 0, 0),
                "net: wininet InternetCheckConnectionA(loopback) is TRUE");
      }
    }

    // winhttp: Open -> Connect -> OpenRequest -> Send -> Receive -> Read.
    {
      using OpenFn = void*(TRT_GUEST_ABI*)(const u16*, u32, const u16*,
                                           const u16*, u32);
      using ConnectFn = void*(TRT_GUEST_ABI*)(void*, const u16*, u16, u32);
      using OpenReqFn = void*(TRT_GUEST_ABI*)(void*, const u16*, const u16*,
                                              const u16*, const u16*,
                                              const u16**, u32);
      using SendFn = i32(TRT_GUEST_ABI*)(void*, const u16*, u32, void*, u32,
                                         u32, uintptr_t);
      using RecvFn = i32(TRT_GUEST_ABI*)(void*, void*);
      using ReadFn = i32(TRT_GUEST_ABI*)(void*, void*, u32, u32*);
      using QueryHFn = i32(TRT_GUEST_ABI*)(void*, u32, const u16*, void*,
                                           u32*, u32*);
      using CloseFn = i32(TRT_GUEST_ABI*)(void*);
      using CrackFn = i32(TRT_GUEST_ABI*)(const u16*, u32, u32, void*);
      using CheckPlat = i32(TRT_GUEST_ABI*)(void);
      auto wh_open = resolve_fn<OpenFn>("winhttp.dll", "WinHttpOpen");
      auto wh_connect = resolve_fn<ConnectFn>("winhttp.dll", "WinHttpConnect");
      auto wh_open_req =
          resolve_fn<OpenReqFn>("winhttp.dll", "WinHttpOpenRequest");
      auto wh_send = resolve_fn<SendFn>("winhttp.dll", "WinHttpSendRequest");
      auto wh_recv =
          resolve_fn<RecvFn>("winhttp.dll", "WinHttpReceiveResponse");
      auto wh_read = resolve_fn<ReadFn>("winhttp.dll", "WinHttpReadData");
      auto wh_query =
          resolve_fn<QueryHFn>("winhttp.dll", "WinHttpQueryHeaders");
      auto wh_close = resolve_fn<CloseFn>("winhttp.dll", "WinHttpCloseHandle");
      auto wh_crack = resolve_fn<CrackFn>("winhttp.dll", "WinHttpCrackUrl");
      auto wh_plat =
          resolve_fn<CheckPlat>("winhttp.dll", "WinHttpCheckPlatform");
      check(wh_open && wh_connect && wh_open_req && wh_send && wh_recv &&
                wh_read && wh_query && wh_close && wh_crack && wh_plat,
            "net: winhttp functions resolve (dll no longer fails to load)");
      if (wh_plat) check(wh_plat(), "net: WinHttpCheckPlatform is TRUE");
      if (wh_crack) {
        // WinHttpCrackUrl: wide URL -> components (nPort + host + path).
        const u16 wurl[] = {'h', 't', 't', 'p', ':', '/', '/', 'e', 'x',
                            'a', 'm', 'p', 'l', 'e', '.', 'c', 'o', 'm',
                            ':', '8', '0', '8', '0', '/', 'a', 0};
        u16 scheme[16], host[64], user[32], pass[32], path[64], extra[64];
        net_test_url_comp_w comp{};
        comp.dwStructSize = (u32)sizeof(comp);
        comp.lpszScheme = scheme;
        comp.dwSchemeLength = 16;
        comp.lpszHostName = host;
        comp.dwHostNameLength = 64;
        comp.lpszUserName = user;
        comp.dwUserNameLength = 32;
        comp.lpszPassword = pass;
        comp.dwPasswordLength = 32;
        comp.lpszUrlPath = path;
        comp.dwUrlPathLength = 64;
        comp.lpszExtraInfo = extra;
        comp.dwExtraInfoLength = 64;
        check(wh_crack(wurl, 0, 0, &comp) && comp.nPort == 8080,
              "net: WinHttpCrackUrl parses a real URL");
      }
      if (wh_open && wh_connect && wh_open_req && wh_send && wh_recv &&
          wh_read && wh_query && wh_close) {
        const u16 agent[] = {'T', 'i', 'r', 'a', 'm', 'i', 's', 'u', 0};
        const u16 server[] = {'1', '2', '7', '.', '0', '.', '0', '.', '1', 0};
        const u16 verb[] = {'G', 'E', 'T', 0};
        const u16 obj[] = {'/', 'h', 'e', 'l', 'l', 'o', 0};
        void* s = wh_open(agent, 1, nullptr, nullptr, 0);
        check(s != nullptr, "net: WinHttpOpen returns a session");
        void* c = s ? wh_connect(s, server, (u16)srv.port, 0) : nullptr;
        check(c != nullptr, "net: WinHttpConnect returns a handle");
        void* r = c ? wh_open_req(c, verb, obj, nullptr, nullptr, nullptr, 0)
                    : nullptr;
        check(r != nullptr, "net: WinHttpOpenRequest returns a handle");
        check(r && wh_send(r, nullptr, 0, nullptr, 0, 0, 0),
              "net: WinHttpSendRequest succeeds to loopback");
        check(r && wh_recv(r, nullptr),
              "net: WinHttpReceiveResponse succeeds");
        if (r && wh_query) {
          u32 status = 0;
          u32 qlen = 4;
          check(wh_query(r, 19u | 0x20000000u, nullptr, &status, &qlen,
                         nullptr) &&
                    status == 200,
                "net: WinHttpQueryHeaders STATUS_CODE is 200");
        }
        if (r && wh_read) {
          char body[64] = {0};
          u32 total = 0;
          while (total < sizeof(body) - 1) {
            u32 n = 0;
            if (!wh_read(r, body + total, (u32)(sizeof(body) - 1 - total),
                         &n) ||
                n == 0)
              break;
            total += n;
          }
          body[total] = 0;
          check(total == 16 && strcmp(body, "Hello, Tiramisu!") == 0,
                "net: WinHttpReadData returns the real body");
        }
        if (r) wh_close(r);
        if (c) wh_close(c);
        if (s) wh_close(s);
      }
    }

    if (srv_thread.joinable()) srv_thread.join();
  }
#endif  // !defined(_WIN32)
}

// run82: horizon-launcher sole missing import icuuc!u_strlen (guest_exit
// code 1 x2 on 0.2.51.0) + Garrys Mod awesomium_process missing
// IMM32!ImmCreateContext. Both must resolve and behave for real.
static void test_run82_icu_imm32() {
  trt_bridge_register_sys_extras();
  trt_bridge_register_imm32();
  auto u_strlen = resolve_fn<i32(TRT_GUEST_ABI*)(const u16*)>("icuuc.dll", "u_strlen");
  auto u_strcpy = resolve_fn<u16*(TRT_GUEST_ABI*)(u16*, const u16*)>("icuuc.dll", "u_strcpy");
  auto u_strcmp = resolve_fn<i32(TRT_GUEST_ABI*)(const u16*, const u16*)>("icuuc.dll", "u_strcmp");
  auto u_strstr = resolve_fn<u16*(TRT_GUEST_ABI*)(const u16*, const u16*)>("icu.dll", "u_strstr");
  check(u_strlen && u_strcpy && u_strcmp && u_strstr,
        "run82 icuuc/icu ustring imports resolve");
  const u16 hello[] = {'h', 'e', 'l', 'l', 'o', 0};
  const u16 ell[] = {'e', 'l', 'l', 0};
  if (u_strlen) {
    check(u_strlen(hello) == 5, "run82 u_strlen counts UTF-16 units");
    check(u_strlen(nullptr) == 0, "run82 u_strlen(null) is 0");
  }
  if (u_strcpy && u_strcmp) {
    u16 buf[8] = {};
    check(u_strcpy(buf, hello) == buf && u_strcmp(buf, hello) == 0,
          "run82 u_strcpy/u_strcmp round-trip");
  }
  if (u_strstr) check(u_strstr(hello, ell) == hello + 1, "run82 u_strstr finds substring");
  auto imm_create = resolve_fn<void*(TRT_GUEST_ABI*)()>("imm32.dll", "ImmCreateContext");
  auto imm_destroy = resolve_fn<i32(TRT_GUEST_ABI*)(void*)>("imm32.dll", "ImmDestroyContext");
  check(imm_create && imm_destroy, "run82 ImmCreateContext/ImmDestroyContext resolve");
  if (imm_create && imm_destroy) {
    void* ctx = imm_create();
    check(ctx != nullptr, "run82 ImmCreateContext returns a context");
    check(imm_destroy(ctx) == 1, "run82 ImmDestroyContext frees it (TRUE)");
    check(imm_destroy(nullptr) == 0, "run82 ImmDestroyContext(null) is FALSE");
  }
}


// Run 86: os-fallback census APIs (Barro 22 / PokeBrawl telemetry).
static void test_run86_os_fallback_apis() {
  trt_bridge_register_winrt();
  auto is_dpi = resolve_fn<i32(TRT_GUEST_ABI*)()>("user32.dll", "IsProcessDPIAware");
  auto l2p = resolve_fn<i32(TRT_GUEST_ABI*)(void*, void*)>(
      "user32.dll", "LogicalToPhysicalPointForPerMonitorDPI");
  auto p2l = resolve_fn<i32(TRT_GUEST_ABI*)(void*, void*)>(
      "user32.dll", "PhysicalToLogicalPointForPerMonitorDPI");
  auto beep = resolve_fn<i32(TRT_GUEST_ABI*)(u32)>("user32.dll", "MessageBeep");
  auto ghost = resolve_fn<void(TRT_GUEST_ABI*)()>(
      "user32.dll", "DisableProcessWindowsGhosting");
  auto affinity = resolve_fn<i32(TRT_GUEST_ABI*)(void*, u32)>(
      "user32.dll", "SetWindowDisplayAffinity");
  auto menu_rect = resolve_fn<i32(TRT_GUEST_ABI*)(void*, void*, u32, void*)>(
      "user32.dll", "GetMenuItemRect");
  auto remove_menu = resolve_fn<i32(TRT_GUEST_ABI*)(void*, u32, u32)>(
      "user32.dll", "RemoveMenu");
  auto set_menu_info = resolve_fn<i32(TRT_GUEST_ABI*)(void*, const void*)>(
      "user32.dll", "SetMenuInfo");
  auto window_from_dc = resolve_fn<void*(TRT_GUEST_ABI*)(void*)>(
      "user32.dll", "WindowFromDC");
  auto perf = resolve_fn<i32(TRT_GUEST_ABI*)(void*, u32)>(
      "kernel32.dll", "K32GetPerformanceInfo");
  auto ro_lang = resolve_fn<i32(TRT_GUEST_ABI*)(i32, void*, void*)>(
      "combase.dll", "RoOriginateLanguageException");
  auto uia_mixed = resolve_fn<i32(TRT_GUEST_ABI*)(void**)>(
      "uiautomationcore.dll", "UiaGetReservedMixedAttributeValue");
  check(is_dpi && l2p && p2l && beep && ghost && affinity && menu_rect &&
            remove_menu && set_menu_info && window_from_dc && perf &&
            ro_lang && uia_mixed,
        "run86 os-fallback APIs resolve from the bridge");
  if (is_dpi) check(is_dpi() == 1, "run86 IsProcessDPIAware is TRUE (96 DPI)");
  if (l2p && p2l) {
    i32 pt[2] = {320, 200};
    check(l2p(nullptr, pt) == 1 && pt[0] == 320 && pt[1] == 200,
          "run86 LogicalToPhysicalPoint identity at 96 DPI");
    check(p2l(nullptr, pt) == 1 && pt[0] == 320 && pt[1] == 200,
          "run86 PhysicalToLogicalPoint identity at 96 DPI");
    check(l2p(nullptr, nullptr) == 0, "run86 LogicalToPhysicalPoint null is FALSE");
  }
  if (beep) check(beep(0) == 1, "run86 MessageBeep succeeds");
  if (ghost) ghost();
  if (affinity) {
    check(affinity((void*)(uintptr_t)0x1234, 0x11) == 1,
          "run86 SetWindowDisplayAffinity WDA_EXCLUDEFROMCAPTURE accepted");
    check(affinity((void*)(uintptr_t)0x1234, 0x99) == 0,
          "run86 SetWindowDisplayAffinity invalid affinity is FALSE");
    check(affinity(nullptr, 0) == 0,
          "run86 SetWindowDisplayAffinity null hwnd is FALSE");
  }
  if (menu_rect && remove_menu && set_menu_info) {
    i32 rc[4] = {1, 2, 3, 4};
    auto issued_menu = create_test_menu(true);
    check(menu_rect(nullptr, issued_menu, 0, rc) == 0 &&
              rc[0] == 0 && rc[3] == 0,
          "run86 GetMenuItemRect fails honestly, rect zeroed");
    check(menu_rect(nullptr, issued_menu, 0, nullptr) == 0,
          "run86 GetMenuItemRect null rect is FALSE");
    check(remove_menu(issued_menu, 0, 0) == 1,
          "run86 RemoveMenu accepts a menu handle we issued");
    check(remove_menu((void*)(uintptr_t)0x80004, 0, 0) == 0 &&
              trt_GetLastError() == 1401,
          "run86 RemoveMenu unknown handle is ERROR_INVALID_MENU_HANDLE");
    u32 mi[10] = {}; mi[0] = 40;
    check(set_menu_info(issued_menu, mi) == 1,
          "run86 SetMenuInfo accepts a valid MENUINFO");
    check(set_menu_info((void*)(uintptr_t)0x80004, mi) == 0 &&
              trt_GetLastError() == 1401,
          "run86 SetMenuInfo unknown handle is ERROR_INVALID_MENU_HANDLE");
    mi[0] = 4;
    check(set_menu_info(issued_menu, mi) == 0 &&
              trt_GetLastError() == 87,
          "run86 SetMenuInfo rejects a short MENUINFO");
  }
  if (window_from_dc) {
    check(window_from_dc(nullptr) == nullptr,
          "run86 WindowFromDC(null) is NULL");
    // Round-trip: a real window's DC maps back to that window.
    using CreateWindowExW_t = void*(TRT_GUEST_ABI*)(u32, const u16*, const u16*,
                                                    u32, i32, i32, i32, i32,
                                                    void*, void*, void*, void*);
    auto create_wnd = resolve_fn<CreateWindowExW_t>(
        "user32.dll", "CreateWindowExW");
    auto get_dc = resolve_fn<void*(TRT_GUEST_ABI*)(void*)>(
        "user32.dll", "GetDC");
    if (create_wnd && get_dc) {
      static const u16 k_cls[] = {'S', 'T', 'A', 'T', 'I', 'C', 0};
      static const u16 k_title[] = {'R', 'u', 'n', '8', '6', 0};
      void* hwnd = create_wnd(0, k_cls, k_title, 0x00CF0000u, 0, 0, 320, 200,
                              nullptr, nullptr, nullptr, nullptr);
      void* hdc = hwnd ? get_dc(hwnd) : nullptr;
      check(!hwnd || (hdc && window_from_dc(hdc) == hwnd),
            "run86 WindowFromDC maps a window DC back to its window");
    }
  }
  if (perf) {
    // x64 PERFORMANCE_INFORMATION: 144 bytes (10 SIZE_Ts + 3 DWORDs +
    // Reserved[10] + tail padding).
    struct {
      u32 cb; u32 pad; u64 f[10]; u32 counts[3]; u32 reserved[10];
    } pi{};
    static_assert(sizeof(pi) == 144, "x64 PERFORMANCE_INFORMATION");
    check(perf(&pi, sizeof(pi)) == 1 && pi.cb == sizeof(pi) &&
              pi.f[3] > pi.f[4] && pi.f[4] > 0 && pi.f[9] == 4096 &&
              pi.counts[1] >= 1 && pi.counts[2] >= 1,
          "run86 K32GetPerformanceInfo fills PERFORMANCE_INFORMATION");
    // The PE32 layout is 96 bytes: same numbers, 32-bit SIZE_Ts.
    struct {
      u32 cb; u32 f[10]; u32 counts[3]; u32 reserved[10];
    } pi32{};
    static_assert(sizeof(pi32) == 96, "x86 PERFORMANCE_INFORMATION");
    check(perf(&pi32, sizeof(pi32)) == 1 && pi32.cb == sizeof(pi32) &&
              pi32.f[9] == 4096 && pi32.counts[1] >= 1,
          "run86 K32GetPerformanceInfo serves the PE32 96-byte layout");
    check(perf(&pi, 8) == 0, "run86 K32GetPerformanceInfo short cb is FALSE");
    check(perf(nullptr, sizeof(pi)) == 0,
          "run86 K32GetPerformanceInfo null is FALSE");
  }
  if (ro_lang)
    check(ro_lang((i32)0x80004005u, nullptr, nullptr) == 0,
          "run86 RoOriginateLanguageException is FALSE (no error-info store)");
  if (uia_mixed) {
    void* v = (void*)(uintptr_t)0x1;
    check(uia_mixed(&v) != 0 && v == nullptr,
          "run86 UiaGetReservedMixedAttributeValue fail-visible, null out");
  }
  // shlwapi ordinals from the Wine spec: #487 = SHLoadIndirectString
  // (4 args), #219 = QISearch (already bridged as QISearch).
  check(trt_abi_arg_count("shlwapi.dll", "#487") == 4 &&
            trt_abi_arg_count("shlwapi.dll", "#219") == 4 &&
            trt_abi_arg_count("shlwapi.dll", "SHLoadIndirectString") == 4,
        "run86 shlwapi #487/#219 ABI arity matches Wine's spec");
  {
    using ShLoad_t = i32(TRT_GUEST_ABI*)(const u16*, u16*, u32, void**);
    auto sh487 = resolve_fn<ShLoad_t>("shlwapi.dll", "#487");
    auto shname = resolve_fn<ShLoad_t>("shlwapi.dll", "SHLoadIndirectString");
    check(sh487 && shname && sh487 == shname,
          "run86 shlwapi #487 resolves to SHLoadIndirectString");
  }
}


static void test_run87_unleashed_os_fallback() {
  // UnleashedRecomp (0.2.51.0): CoGetMalloc / CryptDecodeObjectEx /
  // PFXImportCertStore resolved to the real console DLLs ("os fallback").
  auto co_get_malloc = resolve_fn<i32(TRT_GUEST_ABI*)(u32, void**)>(
      "ole32.dll", "CoGetMalloc");
  auto decode_ex = resolve_fn<i32(TRT_GUEST_ABI*)(u32, const char*, const u8*,
                                                  u32, u32, void*, void*,
                                                  u32*)>(
      "crypt32.dll", "CryptDecodeObjectEx");
  auto pfx_import = resolve_fn<void*(TRT_GUEST_ABI*)(const void*, const u16*,
                                                     u32)>(
      "crypt32.dll", "PFXImportCertStore");
  auto pfx_is = resolve_fn<i32(TRT_GUEST_ABI*)(const void*)>(
      "crypt32.dll", "PFXIsPFXBlob");
  auto pfx_verify = resolve_fn<i32(TRT_GUEST_ABI*)(const void*, const u16*,
                                                   u32)>(
      "crypt32.dll", "PFXVerifyPassword");
  check(co_get_malloc && decode_ex && pfx_import && pfx_is && pfx_verify,
        "run87 Unleashed os-fallback APIs resolve from the bridge");
  if (co_get_malloc) {
    void* malloc_obj = nullptr;
    check(co_get_malloc(1, &malloc_obj) == 0 && malloc_obj,
          "run87 CoGetMalloc(MEMCTX_TASK) returns an IMalloc");
    check(co_get_malloc(2, &malloc_obj) != 0 && !malloc_obj,
          "run87 CoGetMalloc rejects a non-task context");
    check(co_get_malloc(1, nullptr) != 0,
          "run87 CoGetMalloc null out is E_INVALIDARG");
    if (malloc_obj) {
      void** vt = *(void***)malloc_obj;
      auto qi = reinterpret_cast<i32(TRT_GUEST_ABI*)(void*, const void*,
                                                     void**)>(vt[0]);
      auto alloc = reinterpret_cast<void*(TRT_GUEST_ABI*)(void*, u32)>(vt[3]);
      auto realloc_ = reinterpret_cast<void*(TRT_GUEST_ABI*)(void*, void*,
                                                             u32)>(vt[4]);
      auto free_ = reinterpret_cast<void(TRT_GUEST_ABI*)(void*, void*)>(vt[5]);
      auto get_size = reinterpret_cast<u32(TRT_GUEST_ABI*)(void*, void*)>(vt[6]);
      static const u8 iid_imalloc[16] = {2,0,0,0,0,0,0,0,
                                         0xC0,0,0,0,0,0,0,0x46};
      static const u8 iid_bogus[16] = {0x99,0,0,0,0,0,0,0,
                                       0xC0,0,0,0,0,0,0,0x46};
      void* again = nullptr;
      check(qi(malloc_obj, iid_imalloc, &again) == 0 && again == malloc_obj,
            "run87 IMalloc QueryInterface(IID_IMalloc) succeeds");
      check(qi(malloc_obj, iid_bogus, &again) != 0 && !again,
            "run87 IMalloc QueryInterface(bogus) is E_NOINTERFACE");
      u8* block = (u8*)alloc(malloc_obj, 64);
      check(block && get_size(malloc_obj, block) == 64,
            "run87 IMalloc Alloc/GetSize round-trip is exact");
      if (block) {
        block[0] = 0xAB;
        block = (u8*)realloc_(malloc_obj, block, 128);
        check(block && block[0] == 0xAB &&
                  get_size(malloc_obj, block) == 128,
              "run87 IMalloc Realloc preserves contents and size");
        free_(malloc_obj, block);
      }
    }
  }
  if (decode_ex) {
    // DER Name: SEQUENCE { SET { SEQUENCE { OID 2.5.4.3, UTF8 "Test" } } }
    static const u8 der[] = {0x30, 0x0F, 0x31, 0x0D, 0x30, 0x0B,
                             0x06, 0x03, 0x55, 0x04, 0x03,
                             0x0C, 0x04, 'T', 'e', 's', 't'};
    u32 needed = 0;
    check(decode_ex(1, (const char*)(uintptr_t)7, der, sizeof(der), 0,
                    nullptr, nullptr, &needed) == 1 && needed > 0,
          "run87 CryptDecodeObjectEx X509_NAME sizing call");
    std::vector<u8> buf(needed ? needed : 1);
    u32 len = needed;
    check(decode_ex(1, (const char*)(uintptr_t)7, der, sizeof(der), 0,
                    nullptr, buf.data(), &len) == 1 && len == needed,
          "run87 CryptDecodeObjectEx X509_NAME decodes");
    // CERT_NAME_INFO {u32 cRDN; CERT_RDN* rgRDN} (64-bit layout)
    u32 c_rdn = 0;
    void* rg_rdn = nullptr;
    memcpy(&c_rdn, buf.data(), 4);
    memcpy(&rg_rdn, buf.data() + 8, 8);
    bool shape = c_rdn == 1 && rg_rdn;
    check(shape, "run87 decoded name has one RDN");
    if (shape) {
      u32 c_attr = 0;
      void* rg_attr = nullptr;
      memcpy(&c_attr, rg_rdn, 4);
      memcpy(&rg_attr, (u8*)rg_rdn + 8, 8);
      const char* oid = nullptr;
      u32 value_type = 0, cb = 0;
      const u8* pb = nullptr;
      if (c_attr == 1 && rg_attr) {
        memcpy(&oid, rg_attr, 8);
        memcpy(&value_type, (u8*)rg_attr + 8, 4);
        memcpy(&cb, (u8*)rg_attr + 16, 4);
        memcpy(&pb, (u8*)rg_attr + 24, 8);
      }
      check(oid && strcmp(oid, "2.5.4.3") == 0 && value_type == 14 &&
                cb == 4 && pb && memcmp(pb, "Test", 4) == 0,
            "run87 decoded CN attribute is 2.5.4.3 UTF8 \"Test\"");
    }
    u32 small = 4;
    check(decode_ex(1, (const char*)(uintptr_t)7, der, sizeof(der), 0,
                    nullptr, buf.data(), &small) == 0 &&
              small == needed && trt_GetLastError() == 234,
          "run87 CryptDecodeObjectEx small buffer is ERROR_MORE_DATA");
    void* allocated = nullptr;
    u32 alloc_len = 0;
    check(decode_ex(1, (const char*)(uintptr_t)7, der, sizeof(der), 0x8000,
                    nullptr, &allocated, &alloc_len) == 1 && allocated &&
              alloc_len == needed,
          "run87 CryptDecodeObjectEx ALLOC_FLAG allocates");
    free(allocated);
    static const u8 bad[] = {0x30, 0x03, 0x31, 0x01, 0xFF};
    u32 bad_len = 0;
    check(decode_ex(1, (const char*)(uintptr_t)7, bad, sizeof(bad), 0,
                    nullptr, nullptr, &bad_len) == 0,
          "run87 CryptDecodeObjectEx malformed DER fails");
    check(decode_ex(1, (const char*)(uintptr_t)999, der, sizeof(der), 0,
                    nullptr, nullptr, &bad_len) == 0,
          "run87 CryptDecodeObjectEx unknown struct type fails");
  }
  if (pfx_is && pfx_import && pfx_verify) {
    // PFX ::= SEQUENCE { INTEGER 3, ... }
    static u8 pfx_der[] = {0x30, 0x06, 0x02, 0x01, 0x03, 0x30, 0x00, 0x00};
    struct blob { u32 cb; u8* pb; } pfx{(u32)sizeof(pfx_der), pfx_der};
    static u8 not_pfx[] = {0x30, 0x03, 0x02, 0x01, 0x02};
    blob other{(u32)sizeof(not_pfx), not_pfx};
    check(pfx_is(&pfx) == 1, "run87 PFXIsPFXBlob accepts version-3 PFX");
    check(pfx_is(&other) == 0, "run87 PFXIsPFXBlob rejects non-PFX");
    check(pfx_is(nullptr) == 0, "run87 PFXIsPFXBlob null is FALSE");
    check(pfx_import(&pfx, nullptr, 0) == nullptr &&
              trt_GetLastError() == 0x80090020u,
          "run87 PFXImportCertStore fails honestly (NTE_FAIL, no parser)");
    check(pfx_import(nullptr, nullptr, 0) == nullptr &&
              trt_GetLastError() == 87,
          "run87 PFXImportCertStore null blob is ERROR_INVALID_PARAMETER");
    check(pfx_verify(&pfx, nullptr, 0) == 0,
          "run87 PFXVerifyPassword cannot verify offline");
  }
}



static void test_run95_hl_tetrio_os_fallback() {
  // Half-Life hl.exe (0.2.51.0) + TETR.IO Setup.exe (0.2.52.0): these
  // resolved to the real console DLLs ("os fallback") and host-faulted.
  auto get_long_a = resolve_fn<u32(TRT_GUEST_ABI*)(const char*, char*, u32)>(
      "kernel32.dll", "GetLongPathNameA");
  auto lstrcat_w = resolve_fn<void*(TRT_GUEST_ABI*)(u16*, const u16*)>(
      "kernel32.dll", "lstrcatW");
  auto lstrcpyn_w = resolve_fn<void*(TRT_GUEST_ABI*)(u16*, const u16*, int)>(
      "kernel32.dll", "lstrcpynW");
  auto get_priv_w = resolve_fn<u32(TRT_GUEST_ABI*)(const u16*, const u16*,
                                                   const u16*, u16*, u32,
                                                   const u16*)>(
      "kernel32.dll", "GetPrivateProfileStringW");
  auto write_priv_w = resolve_fn<int(TRT_GUEST_ABI*)(const u16*, const u16*,
                                                     const u16*, const u16*)>(
      "kernel32.dll", "WritePrivateProfileStringW");
  auto load_bitmap_w = resolve_fn<void*(TRT_GUEST_ABI*)(void*, const u16*)>(
      "user32.dll", "LoadBitmapW");
  auto exit_windows = resolve_fn<int(TRT_GUEST_ABI*)(u32, u32)>(
      "user32.dll", "ExitWindowsEx");
  auto reg_enum_w = resolve_fn<int(TRT_GUEST_ABI*)(u64, u32, u16*, u32)>(
      "advapi32.dll", "RegEnumKeyW");
  auto il_add_masked = resolve_fn<int(TRT_GUEST_ABI*)(void*, void*, u32)>(
      "comctl32.dll", "ImageList_AddMasked");
  auto il_create = resolve_fn<void*(TRT_GUEST_ABI*)(int, int, u32, int, int)>(
      "comctl32.dll", "ImageList_Create");
  auto il_count = resolve_fn<int(TRT_GUEST_ABI*)(void*)>(
      "comctl32.dll", "ImageList_GetImageCount");
  check(get_long_a && lstrcat_w && lstrcpyn_w && get_priv_w && write_priv_w &&
            load_bitmap_w && exit_windows && reg_enum_w && il_add_masked,
        "run95 HL/TETR.IO os-fallback APIs resolve from the bridge");
  // x86 arity must be exact or the guest stack drifts (4-arg default).
  check(trt_abi_arg_count("kernel32", "GetLongPathNameA") == 3 &&
            trt_abi_arg_count("kernel32", "lstrcatW") == 2 &&
            trt_abi_arg_count("kernel32", "lstrcpynW") == 3 &&
            trt_abi_arg_count("kernel32", "GetPrivateProfileStringW") == 6 &&
            trt_abi_arg_count("kernel32", "WritePrivateProfileStringW") == 4 &&
            trt_abi_arg_count("user32", "LoadBitmapW") == 2 &&
            trt_abi_arg_count("user32", "ExitWindowsEx") == 2 &&
            trt_abi_arg_count("comctl32", "ImageList_AddMasked") == 3 &&
            trt_abi_arg_count("advapi32", "RegEnumKeyW") == 4,
        "run95 x86 arity exact for HL/TETR.IO APIs");
  if (get_long_a) {
    char buf[64] = {};
    check(get_long_a("C:\\Games\\hl.exe", buf, sizeof(buf)) == 15 &&
              strcmp(buf, "C:\\Games\\hl.exe") == 0,
          "run95 GetLongPathNameA copies the path");
    check(get_long_a("C:\\Games\\hl.exe", buf, 4) == 16,
          "run95 GetLongPathNameA small buffer returns needed size");
    check(get_long_a(nullptr, buf, sizeof(buf)) == 0,
          "run95 GetLongPathNameA null source fails");
  }
  if (lstrcat_w && lstrcpyn_w) {
    u16 dst[32] = {'C', ':', '\\', 0};
    const u16 src[] = {'h', 'l', '.', 'e', 'x', 'e', 0};
    check(lstrcat_w(dst, src) == (void*)dst && dst[3] == 'h' && dst[9] == 0,
          "run95 lstrcatW appends and returns dest");
    u16 small[4] = {};
    check(lstrcpyn_w(small, src, 4) == (void*)small && small[0] == 'h' &&
              small[2] == '.' && small[3] == 0,
          "run95 lstrcpynW truncates with NUL");
    check(lstrcpyn_w(small, src, 0) == (void*)small,
          "run95 lstrcpynW zero capacity is a no-op");
  }
  if (get_priv_w && write_priv_w) {
    const u16 file[] = {'C', ':', '\\', 'T', 'e', 'm', 'p', '\\',
                        'r', 'u', 'n', '9', '5', '.', 'i', 'n', 'i', 0};
    const u16 sec[] = {'S', 'e', 't', 'u', 'p', 0};
    const u16 key[] = {'P', 'a', 't', 'h', 0};
    const u16 val[] = {'C', ':', '\\', 'T', 'e', 't', 'r', 0};
    const u16 def[] = {'n', 'o', 'n', 'e', 0};
    u16 out[64] = {};
    check(write_priv_w(sec, key, val, file) == 1,
          "run95 WritePrivateProfileStringW writes");
    check(get_priv_w(sec, key, def, out, 64, file) == 7 && out[0] == 'C' &&
              out[6] == 'r' && out[7] == 0,
          "run95 GetPrivateProfileStringW reads back its own write");
    const u16 missing[] = {'N', 'o', 'p', 'e', 0};
    check(get_priv_w(sec, missing, def, out, 64, file) == 4 &&
              out[0] == 'n',
          "run95 GetPrivateProfileStringW default on miss");
    memset(out, 0xFF, sizeof(out));
    check(get_priv_w(sec, nullptr, nullptr, out, 64, file) == 5 &&
              out[0] == 'P' && out[4] == 0 && out[5] == 0,
          "run95 GetPrivateProfileStringW enumerates keys double-NUL");
    check(write_priv_w(sec, key, nullptr, file) == 1 &&
              get_priv_w(sec, key, def, out, 64, file) == 4,
          "run95 WritePrivateProfileStringW NULL value deletes the key");
  }
  if (load_bitmap_w) {
    check(load_bitmap_w(nullptr, (const u16*)(uintptr_t)32754) != nullptr,
          "run95 LoadBitmapW OEM bitmap returns a handle");
    const u16 name[] = {'n', 'o', 'p', 'e', 0};
    check(load_bitmap_w((void*)(uintptr_t)0x12340000, name) == nullptr,
          "run95 LoadBitmapW missing resource fails named");
  }
  if (exit_windows) {
    check(exit_windows(0x2 /*EWX_REBOOT*/, 0) == 0,
          "run95 ExitWindowsEx refuses (no shutdown privilege)");
  }
  if (reg_enum_w) {
    u16 name[64] = {};
    check(reg_enum_w(0x80000002ULL /*HKEY_LOCAL_MACHINE*/, 0, name, 64) == 0 ||
              reg_enum_w(0x80000002ULL, 0, name, 64) == 259,
          "run95 RegEnumKeyW enumerates or reports no-more-items");
    check(reg_enum_w(0xDEADULL, 0, name, 64) != 0,
          "run95 RegEnumKeyW invalid handle fails");
  }
  if (il_add_masked && il_create && il_count) {
    void* himl = il_create(16, 16, 0x1, 4, 4);
    check(himl && il_add_masked(himl, nullptr, 0x00FF00FFu) == 0 &&
              il_count(himl) == 1,
          "run95 ImageList_AddMasked appends like Add");
    check(il_add_masked(nullptr, nullptr, 0) == -1,
          "run95 ImageList_AddMasked invalid list is -1");
  }
}


static void test_run101_shlwapi_strcmp() {
  // Super Fancy Pants Adventure (0.2.51.0): 9x returned code19, x86
  // lane, 0 presents; only logged API SHLWAPI!StrCmpW "(os fallback)".
  // Records are pre-fix (bridged in the 0.2.52.0 wine-shell pile); this
  // locks the whole StrCmp family resolving from the bridge.
  auto cmp_w = resolve_fn<int(TRT_GUEST_ABI*)(const u16*, const u16*)>(
      "shlwapi.dll", "StrCmpW");
  auto cmp_a = resolve_fn<int(TRT_GUEST_ABI*)(const char*, const char*)>(
      "shlwapi.dll", "StrCmpA");
  auto cmp_iw = resolve_fn<int(TRT_GUEST_ABI*)(const u16*, const u16*)>(
      "shlwapi.dll", "StrCmpIW");
  auto cmp_ia = resolve_fn<int(TRT_GUEST_ABI*)(const char*, const char*)>(
      "shlwapi.dll", "StrCmpIA");
  auto cmp_nw = resolve_fn<int(TRT_GUEST_ABI*)(const u16*, const u16*, int)>(
      "shlwapi.dll", "StrCmpNW");
  auto cmp_na = resolve_fn<int(TRT_GUEST_ABI*)(const char*, const char*, int)>(
      "shlwapi.dll", "StrCmpNA");
  auto cmp_niw = resolve_fn<int(TRT_GUEST_ABI*)(const u16*, const u16*, int)>(
      "shlwapi.dll", "StrCmpNIW");
  auto cmp_nia = resolve_fn<int(TRT_GUEST_ABI*)(const char*, const char*, int)>(
      "shlwapi.dll", "StrCmpNIA");
  check(cmp_w && cmp_a && cmp_iw && cmp_ia && cmp_nw && cmp_na && cmp_niw &&
            cmp_nia,
        "run101 SHLWAPI StrCmp family resolves from the bridge");
  check(trt_abi_arg_count("shlwapi", "StrCmpW") == 2 &&
            trt_abi_arg_count("shlwapi", "StrCmpA") == 2 &&
            trt_abi_arg_count("shlwapi", "StrCmpIW") == 2 &&
            trt_abi_arg_count("shlwapi", "StrCmpIA") == 2 &&
            trt_abi_arg_count("shlwapi", "StrCmpNW") == 3 &&
            trt_abi_arg_count("shlwapi", "StrCmpNA") == 3 &&
            trt_abi_arg_count("shlwapi", "StrCmpNIW") == 3 &&
            trt_abi_arg_count("shlwapi", "StrCmpNIA") == 3,
        "run101 x86 arity exact for StrCmp family");
  if (cmp_w && cmp_iw && cmp_nw && cmp_niw) {
    const u16 fancy[] = {'F', 'a', 'n', 'c', 'y', 0};
    const u16 fancy2[] = {'F', 'a', 'n', 'c', 'y', 0};
    const u16 pants[] = {'P', 'a', 'n', 't', 's', 0};
    const u16 lower[] = {'f', 'a', 'n', 'c', 'y', 0};
    check(cmp_w(fancy, fancy2) == 0 && cmp_w(fancy, pants) < 0 &&
              cmp_w(pants, fancy) > 0,
          "run101 StrCmpW equal/less/greater");
    check(cmp_w(fancy, lower) != 0 && cmp_iw(fancy, lower) == 0,
          "run101 StrCmpIW folds case, StrCmpW does not");
    check(cmp_nw(fancy, pants, 0) == 0 && cmp_nw(fancy, fancy2, 3) == 0 &&
              cmp_nw(fancy, pants, 5) < 0 && cmp_niw(fancy, lower, 5) == 0,
          "run101 StrCmpNW/NIW honor the count");
    check(cmp_w(nullptr, nullptr) == 0 && cmp_w(nullptr, fancy) < 0 &&
              cmp_w(fancy, nullptr) > 0,
          "run101 StrCmpW NULL compares as empty, never faults");
  }
  if (cmp_a && cmp_ia && cmp_na && cmp_nia) {
    check(cmp_a("Fancy", "Fancy") == 0 && cmp_a("Fancy", "Pants") < 0 &&
              cmp_ia("Fancy", "fancy") == 0 && cmp_a("Fancy", "fancy") != 0,
          "run101 StrCmpA/IA equal/less/case-fold");
    check(cmp_na("Fancy", "Pants", 0) == 0 &&
              cmp_na("Fancy", "FanXX", 3) == 0 &&
              cmp_nia("Fancy", "fanXX", 3) == 0 &&
              cmp_na("Fancy", "FanXX", 5) != 0,
          "run101 StrCmpNA/NIA honor the count");
  }
}


static void test_run102_umineko_omori_undertale() {
  // Umineko (0.2.52.0) host-faulted 0xc0000005 at tiramisu+0xa79c80 with
  // WINMM midiStream* + msvcrt _filbuf/_flsbuf/_isctype/_pctype/_stricoll
  // os-fallback; OMORI + Undertale returned code 19 naming desktop /
  // security / psapi / dbghelp / GDI / keybd_event os-fallback surface.
  // All of it must resolve from the bridge with exact x86 arity.
  struct named { const char* mod; const char* name; };
  const named names[] = {
      {"winmm.dll", "midiStreamOpen"}, {"winmm.dll", "midiStreamClose"},
      {"winmm.dll", "midiStreamOut"}, {"winmm.dll", "midiStreamProperty"},
      {"winmm.dll", "midiStreamRestart"}, {"winmm.dll", "midiStreamStop"},
      {"winmm.dll", "midiStreamPause"},
      {"msvcrt.dll", "_filbuf"}, {"msvcrt.dll", "_flsbuf"},
      {"msvcrt.dll", "_isctype"}, {"msvcrt.dll", "_pctype"},
      {"msvcrt.dll", "_stricoll"},
      {"kernel32.dll", "CreateRemoteThread"},
      {"kernel32.dll", "CreateRemoteThreadEx"},
      {"kernel32.dll", "GetComputerNameExW"},
      {"kernel32.dll", "GetComputerNameExA"},
      {"kernel32.dll", "QueryDosDeviceW"}, {"kernel32.dll", "QueryDosDeviceA"},
      {"advapi32.dll", "GetKernelObjectSecurity"},
      {"advapi32.dll", "SetKernelObjectSecurity"},
      {"advapi32.dll", "ImpersonateNamedPipeClient"},
      {"psapi.dll", "GetPerformanceInfo"}, {"psapi.dll", "QueryWorkingSetEx"},
      {"dbghelp.dll", "SymGetSearchPathW"}, {"dbghelp.dll", "SymGetSearchPathA"},
      {"dbghelp.dll", "SymSetSearchPathW"}, {"dbghelp.dll", "SymSetSearchPathA"},
      {"user32.dll", "CreateDesktopW"}, {"user32.dll", "CreateDesktopA"},
      {"user32.dll", "CloseDesktop"}, {"user32.dll", "CreateWindowStationW"},
      {"user32.dll", "CreateWindowStationA"},
      {"user32.dll", "CloseWindowStation"}, {"user32.dll", "keybd_event"},
      {"gdi32.dll", "GetCharacterPlacementA"},
      {"gdi32.dll", "GetCharacterPlacementW"},
      {"gdi32.dll", "GetFontLanguageInfo"}, {"gdi32.dll", "GetGlyphOutlineA"},
  };
  bool all = true;
  for (const named& n : names)
    if (!trt_resolve_module(nullptr, n.mod, n.name, 0)) all = false;
  check(all, "run102 Umineko/OMORI/Undertale surface resolves from bridge");
  check(trt_abi_arg_count("winmm", "midiStreamOpen") == 6 &&
            trt_abi_arg_count("winmm", "midiStreamOut") == 3 &&
            trt_abi_arg_count("winmm", "midiStreamProperty") == 3 &&
            trt_abi_arg_count("kernel32", "CreateRemoteThread") == 7 &&
            trt_abi_arg_count("kernel32", "QueryDosDeviceW") == 3 &&
            trt_abi_arg_count("advapi32", "GetKernelObjectSecurity") == 5 &&
            trt_abi_arg_count("advapi32", "ImpersonateNamedPipeClient") == 1 &&
            trt_abi_arg_count("psapi", "GetPerformanceInfo") == 2 &&
            trt_abi_arg_count("psapi", "QueryWorkingSetEx") == 3 &&
            trt_abi_arg_count("dbghelp", "SymGetSearchPathW") == 3 &&
            trt_abi_arg_count("dbghelp", "SymSetSearchPathW") == 2 &&
            trt_abi_arg_count("user32", "CreateDesktopW") == 6 &&
            trt_abi_arg_count("user32", "CreateWindowStationW") == 4 &&
            trt_abi_arg_count("user32", "keybd_event") == 4 &&
            trt_abi_arg_count("gdi32", "GetCharacterPlacementA") == 6 &&
            trt_abi_arg_count("gdi32", "GetFontLanguageInfo") == 1 &&
            trt_abi_arg_count("msvcrt", "_filbuf") == 1 &&
            trt_abi_arg_count("msvcrt", "_flsbuf") == 2 &&
            trt_abi_arg_count("msvcrt", "_isctype") == 2 &&
            trt_abi_arg_count("msvcrt", "_stricoll") == 2,
        "run102 x86 arity exact");

  // midiStream lifecycle + property round-trip + header consumption.
  auto ms_open = resolve_fn<u32(TRT_GUEST_ABI*)(void**, u32*, u32, u64, u64,
                                                 u32)>("winmm.dll",
                                                       "midiStreamOpen");
  auto ms_close = resolve_fn<u32(TRT_GUEST_ABI*)(void*)>("winmm.dll",
                                                         "midiStreamClose");
  auto ms_out = resolve_fn<u32(TRT_GUEST_ABI*)(void*, void*, u32)>(
      "winmm.dll", "midiStreamOut");
  auto ms_prop = resolve_fn<u32(TRT_GUEST_ABI*)(void*, u8*, u32)>(
      "winmm.dll", "midiStreamProperty");
  auto ms_restart = resolve_fn<u32(TRT_GUEST_ABI*)(void*)>(
      "winmm.dll", "midiStreamRestart");
  auto ms_stop = resolve_fn<u32(TRT_GUEST_ABI*)(void*)>("winmm.dll",
                                                        "midiStreamStop");
  if (ms_open && ms_close && ms_out && ms_prop && ms_restart && ms_stop) {
    void* hms = nullptr;
    u32 dev = 0xFFFFFFFFu;  // MIDI_MAPPER
    check(ms_open(&hms, &dev, 0, 0, 0, 0) == 0 && hms && dev == 0,
          "run102 midiStreamOpen maps MAPPER to device 0");
    u32 bad_dev = 7;
    void* bad_h = nullptr;
    check(ms_open(&bad_h, &bad_dev, 0, 0, 0, 0) == 2,
          "run102 midiStreamOpen bad device is MMSYSERR_BADDEVICEID");
    u8 prop[8] = {};
    u32 cb = 8, val = 480;
    memcpy(prop, &cb, 4); memcpy(prop + 4, &val, 4);
    check(ms_prop(hms, prop, 0x80000001u) == 0,  // MIDIPROP_SET|TIMEDIV
          "run102 midiStreamProperty set timediv");
    val = 0; memcpy(prop + 4, &val, 4);
    check(ms_prop(hms, prop, 1) == 0 && memcpy(&val, prop + 4, 4) && val == 480,
          "run102 midiStreamProperty get timediv round-trips");
    check(ms_prop(hms, prop, 99) == 11,
          "run102 midiStreamProperty unknown property rejected");
    u8 hdr[64] = {};
    u32 hdr_flags = 0x12;  // MHDR_PREPARED | MHDR_INQUEUE at +24
    memcpy(hdr + 24, &hdr_flags, 4);
    check(ms_restart(hms) == 0 && ms_out(hms, hdr, sizeof(hdr)) == 0 &&
              ms_stop(hms) == 0,
          "run102 midiStream restart/out/stop");
    memcpy(&hdr_flags, hdr + 24, 4);
    check((hdr_flags & 1) && !(hdr_flags & 0x10),
          "run102 midiStreamOut marks MHDR_DONE, clears INQUEUE");
    check(ms_close(hms) == 0 && ms_close(hms) == 4,
          "run102 midiStreamClose then double-close is INVALHANDLE");
  }

  // psapi performance info + working-set residency.
  auto perf = resolve_fn<int(TRT_GUEST_ABI*)(void*, u32)>(
      "psapi.dll", "GetPerformanceInfo");
  if (perf) {
    u8 buf[144] = {};
    check(perf(buf, sizeof(buf)) == 1, "run102 psapi GetPerformanceInfo");
    u32 got_cb = 0;
    memcpy(&got_cb, buf, 4);
    check(got_cb == 144, "run102 PERFORMANCE_INFORMATION cb filled");
    check(perf(buf, 8) == 0, "run102 GetPerformanceInfo small cb fails");
  }
  auto ws = resolve_fn<int(TRT_GUEST_ABI*)(void*, void*, u32)>(
      "psapi.dll", "QueryWorkingSetEx");
  if (ws) {
    u8 entry[16] = {};
    void* addr = (void*)&test_run102_umineko_omori_undertale;
    memcpy(entry, &addr, 8);
    check(ws(nullptr, entry, sizeof(entry)) == 1,
          "run102 QueryWorkingSetEx answers");
  }

  // dbghelp search path round-trip.
  auto sym_init = resolve_fn<int(TRT_GUEST_ABI*)(void*, const u16*, int)>(
      "dbghelp.dll", "SymInitializeW");
  auto sym_set = resolve_fn<int(TRT_GUEST_ABI*)(void*, const u16*)>(
      "dbghelp.dll", "SymSetSearchPathW");
  auto sym_get = resolve_fn<int(TRT_GUEST_ABI*)(void*, u16*, u32)>(
      "dbghelp.dll", "SymGetSearchPathW");
  if (sym_init && sym_set && sym_get) {
    void* proc = (void*)(uintptr_t)0x102102;
    check(sym_init(proc, nullptr, 0) == 1, "run102 SymInitializeW");
    const u16 path[] = {'C', ':', '\\', 's', 'y', 'm', 0};
    check(sym_set(proc, path) == 1, "run102 SymSetSearchPathW");
    u16 out[64] = {};
    check(sym_get(proc, out, 64) == 1 && out[0] == 'C' && out[3] == 's' &&
              out[6] == 0,
          "run102 SymGetSearchPathW round-trips");
    u16 tiny[2] = {};
    check(sym_get(proc, tiny, 2) == 0,
          "run102 SymGetSearchPathW small buffer fails");
  }

  // kernel32 name/device/remote-thread validation.
  auto comp_ex = resolve_fn<int(TRT_STDCALL*)(u32, u16*, u32*)>(
      "kernel32.dll", "GetComputerNameExW");
  if (comp_ex) {
    u16 name[64] = {};
    u32 size = 64;
    check(comp_ex(1, name, &size) == 1 && size > 0 && name[size] == 0,
          "run102 GetComputerNameExW DnsHostname");
    size = 64;
    check(comp_ex(2, name, &size) == 1 && size == 0,
          "run102 GetComputerNameExW DnsDomain empty");
    size = 1;
    check(comp_ex(1, name, &size) == 0 && size > 1,
          "run102 GetComputerNameExW reports required size");
  }
  auto qdd = resolve_fn<u32(TRT_STDCALL*)(const u16*, u16*, u32)>(
      "kernel32.dll", "QueryDosDeviceW");
  if (qdd) {
    u16 target[256] = {};
    const u32 n = qdd(nullptr, target, 256);
    check(n > 4 && target[0] == 'C' && target[2] == 0 && target[n - 1] == 0,
          "run102 QueryDosDeviceW lists drives double-null");
    const u16 c_drive[] = {'C', ':', 0};
    const u32 m = qdd(c_drive, target, 256);
    check(m > 2 && target[0] == '\\' && target[m - 1] == 0,
          "run102 QueryDosDeviceW C: resolves to device path");
    const u16 nope[] = {'Q', ':', 0};
    check(qdd(nope, target, 256) == 0,
          "run102 QueryDosDeviceW unknown drive fails");
  }
  auto remote = resolve_fn<u64(TRT_STDCALL*)(void*, void*, u64, void*, void*,
                                             u32, u32*)>(
      "kernel32.dll", "CreateRemoteThread");
  if (remote)
    check(remote((void*)(uintptr_t)0x1234, nullptr, 0, nullptr, nullptr, 0,
                 nullptr) == 0,
          "run102 CreateRemoteThread other process is invalid handle");

  auto init = resolve_fn<void**(TRT_GUEST_ABI*)()>("secur32.dll", "InitSecurityInterfaceW");
  auto table = init ? init() : nullptr;
  check(table && table == init() && table[2] && table[17] && table[2] != table[17],
        "SSPI publishes separate credentials and package queries");
  if (table && table[2]) {
    u32 sentinel = 77;
    auto attrs = (i32(TRT_GUEST_ABI*)(void*,u32,void*))table[2];
    check((u32)attrs(nullptr, 1, &sentinel) == 0x80090302u && sentinel == 77,
          "unsupported credentials query leaves output alone");
  }
  // advapi32 security descriptor round-trip + impersonation failure.
  auto set_sd = resolve_fn<int(TRT_GUEST_ABI*)(void*, u32, const void*)>(
      "advapi32.dll", "SetKernelObjectSecurity");
  auto get_sd = resolve_fn<int(TRT_GUEST_ABI*)(void*, u32, void*, u32, u32*)>(
      "advapi32.dll", "GetKernelObjectSecurity");
  auto impersonate = resolve_fn<int(TRT_GUEST_ABI*)(void*)>(
      "advapi32.dll", "ImpersonateNamedPipeClient");
  if (set_sd && get_sd) {
    void* handle = (void*)(uintptr_t)0x102999;
    u8 sd[20] = {1, 0, 0x00, 0x80};
    check(set_sd(handle, 4, sd) == 1, "run102 SetKernelObjectSecurity");
    u8 out[64] = {};
    u32 needed = 0;
    check(get_sd(handle, 4, out, sizeof(out), &needed) == 1 &&
              needed == 20 && out[0] == 1,
          "run102 GetKernelObjectSecurity round-trips");
    check(get_sd(handle, 4, out, 4, &needed) == 0 && needed == 20,
          "run102 GetKernelObjectSecurity small buffer reports needed");
    u8 relative[32] = {1,0,0,0x80,20};
    relative[20] = relative[21] = 1;
    relative[27] = 5;
    relative[28] = 42;
    check(set_sd(handle, 1, relative) && get_sd(handle, 1, out, sizeof(out), &needed) &&
          needed == 32 && !memcmp(out,relative,32), "relative SID starts immediately after header");
    relative[4] = 21;
    check(!set_sd(handle,1,relative) && trt_GetLastError() == 1338 &&
          get_sd(handle,1,out,sizeof(out),&needed) && needed == 32 && out[4] == 20,
          "bad descriptor does not replace a valid record");
    u8 acl[32] = {1,0,4,0x80};
    acl[16] = 24; acl[20] = 99; acl[24] = 2; acl[26] = 8;
    check(set_sd(handle,4,acl) && get_sd(handle,4,out,sizeof(out),&needed) &&
          needed == 32 && !out[20] && out[24] == 2, "ACL size and padding respected");
    acl[27] = 2;
    check(!set_sd(handle,4,acl), "oversize ACL rejected before copy");
  }
  if (impersonate)
    check(impersonate(nullptr) == 0,
          "run102 ImpersonateNamedPipeClient named failure");

  // user32 desktop/station lifecycle.
  auto create_desktop = resolve_fn<void*(TRT_STDCALL*)(const u16*, const u16*,
                                                       void*, u32, u32, void*)>(
      "user32.dll", "CreateDesktopW");
  auto close_desktop = resolve_fn<int(TRT_STDCALL*)(void*)>("user32.dll",
                                                            "CloseDesktop");
  auto create_station = resolve_fn<void*(TRT_STDCALL*)(const u16*, u32, u32,
                                                       void*)>(
      "user32.dll", "CreateWindowStationW");
  auto close_station = resolve_fn<int(TRT_STDCALL*)(void*)>(
      "user32.dll", "CloseWindowStation");
  if (create_desktop && close_desktop && create_station && close_station) {
    const u16 dname[] = {'D', 'e', 'f', 'a', 'u', 'l', 't', 0};
    void* desk = create_desktop(dname, nullptr, nullptr, 0, 0x1FF, nullptr);
    void* station = create_station(dname, 0, 0x1FF, nullptr);
    check(desk && station && desk != station,
          "run102 CreateDesktopW/CreateWindowStationW handles");
    check(close_desktop(station) == 0 && close_station(desk) == 0,
          "run102 desktop/station close rejects wrong kind");
    check(close_desktop(desk) == 1 && close_station(station) == 1 &&
              close_desktop(desk) == 0,
          "run102 CloseDesktop/CloseWindowStation lifecycle");
  }

  // gdi32 character placement (x64 GCP_RESULTS layout).
  auto placement = resolve_fn<u32(TRT_GUEST_ABI*)(void*, const char*, int,
                                                  int, void*, u32)>(
      "gdi32.dll", "GetCharacterPlacementA");
  if (placement) {
    char out_str[8] = {};
    u32 order[4] = {};
    i32 dx[4] = {}, caret[4] = {};
    u8 results[64] = {};
    u32 struct_size = 64;
    memcpy(results, &struct_size, 4);
    void* fields[] = {out_str, order, dx, caret, nullptr, nullptr};
    for (int i = 0; i < 6; ++i) memcpy(results + 8 + i * 8, &fields[i], 8);
    const u32 extent = placement(nullptr, "abc", 3, 0, results, 0);
    check(extent != 0 && (extent & 0xFFFFu) > 0,
          "run102 GetCharacterPlacementA extent");
    check(memcmp(out_str, "abc", 3) == 0 && order[0] == 0 && order[2] == 2 &&
              dx[0] > 0 && caret[0] == 0 && caret[2] == 2 * dx[0],
          "run102 GetCharacterPlacementA fills out/order/dx/caret");
    u32 nglyphs = 0;
    memcpy(&nglyphs, results + 56, 4);
    check(nglyphs == 3, "run102 GetCharacterPlacementA nGlyphs");
  }
  auto font_lang = resolve_fn<u32(TRT_GUEST_ABI*)(void*)>(
      "gdi32.dll", "GetFontLanguageInfo");
  if (font_lang)
    check(font_lang(nullptr) == 0, "run102 GetFontLanguageInfo Latin font");

  // msvcrt classification table + collation.
  auto isctype = resolve_fn<i32(TRT_GUEST_ABI*)(i32, i32)>("msvcrt.dll",
                                                           "_isctype");
  auto stricoll = resolve_fn<i32(TRT_GUEST_ABI*)(const char*, const char*)>(
      "msvcrt.dll", "_stricoll");
  if (isctype)
    check(isctype('A', 0x0001) != 0 && isctype('a', 0x0001) == 0 &&
              isctype('5', 0x0004) != 0 && isctype(-1, 0xFFFF) == 0,
          "run102 _isctype masks");
  if (stricoll)
    check(stricoll("Umineko", "umineko") == 0 && stricoll("a", "B") < 0,
          "run102 _stricoll case-insensitive");
  void* pctype_export = trt_resolve_module(nullptr, "msvcrt.dll", "_pctype", 0);
  if (pctype_export) {
    const u16* table = *(u16* const*)pctype_export;
    check(table && (table['A' + 1] & 0x0001) && (table['5' + 1] & 0x0004),
          "run102 _pctype table classifies");
  }
}

static void test_run96_outlast() {
  // Outlast (0.2.52.0): OLGame PE64 host-faulted in native_mapping on
  // steam_api SteamGameServerNetworking/Utils + d3dx11_43 D3DX11CheckVersion
  // (WININET InternetSetStatusCallbackW os-fallback), and aborted code 3 in
  // guest MSVCR100 with ~48 msvcrt names os-fallback. OutlastLauncher PE32
  // named 14 MSVCR100 imports. All must resolve from the bridge now.
  const char* msvcrt_names[] = {
      "??2@YAPEAX_K@Z", "??3@YAXPEAX@Z", "??_U@YAPEAX_K@Z", "??_V@YAXPEAX@Z",
      "?terminate@@YAXXZ", "??0exception@@QEAA@AEBQEBDH@Z",
      "??0exception@@QEAA@AEBV0@@Z", "??1exception@@UEAA@XZ",
      "?what@exception@@UEBAPEBDXZ", "??1type_info@@UEAA@XZ", "_iob",
      "__pioinfo", "__badioinfo", "__mb_cur_max", "_clearfp", "_controlfp",
      "_controlfp_s", "_configthreadlocale", "_invoke_watson", "_XcptFilter",
      "__CxxFrameHandler", "_CxxThrowException", "_purecall", "_onexit",
      "_callnewh", "__unDName", "_isatty", "_itoa", "_ltoa", "atol",
      "isleadbyte", "_ismbblead", "iswpunct", "iswprint", "iswxdigit",
      "wctomb", "mbtowc", "_mbscmp", "modff", "acosf", "asinf", "ceilf",
      "ctime", "_wctime", "_strtime", "_strdate", "_tempnam", "_wfullpath",
      "_wsopen", "__wgetmainargs", "__winitenv",
  };
  bool all = true;
  for (const char* n : msvcrt_names)
    if (!trt_resolve_module(nullptr, "msvcrt.dll", n, 0)) all = false;
  check(all, "run96 Outlast msvcrt surface resolves from the bridge");
  const char* vc10_names[] = {
      "_configthreadlocale", "_commode", "_fmode", "__set_app_type",
      "_invoke_watson", "_controlfp_s", "__winitenv", "exit", "_XcptFilter",
      "_exit", "_cexit", "__wgetmainargs", "_wcsicmp", "__setusermatherr",
  };
  all = true;
  for (const char* n : vc10_names)
    if (!trt_resolve_module(nullptr, "msvcr100.dll", n, 0)) all = false;
  check(all, "run96 OutlastLauncher MSVCR100 imports resolve");
  check(trt_resolve_module(nullptr, "steam_api.dll",
                           "SteamGameServerNetworking", 0) &&
            trt_resolve_module(nullptr, "steam_api64.dll",
                               "SteamGameServerUtils", 0) &&
            trt_resolve_module(nullptr, "steam_api.dll",
                               "SteamGameServerHTTP", 0),
        "run96 legacy flat SteamGameServer accessors resolve");
  check(trt_resolve_module(nullptr, "msvcp100.dll",
                           "?_Xout_of_range@std@@YAXPEBD@Z", 0) &&
            trt_resolve_module(nullptr, "msvcp100.dll",
                               "?_Xlength_error@std@@YAXPEBD@Z", 0) &&
            trt_resolve_module(
                nullptr, "msvcp100.dll",
                "?_Orphan_all@_Container_base0@std@@QEAAXXZ", 0),
        "run96 msvcp100 named imports resolve");
  check(trt_abi_arg_count("steam_api", "SteamGameServerNetworking") == 0 &&
            trt_abi_arg_count("steam_api", "SteamGameServerUtils") == 0 &&
            trt_abi_arg_count("d3dx11_43", "D3DX11CheckVersion") == 2 &&
            trt_abi_arg_count("wininet", "InternetSetStatusCallbackW") == 2 &&
            trt_abi_arg_count("kernel32", "IsBadReadPtr") == 2 &&
            trt_abi_arg_count("kernel32", "IsBadCodePtr") == 1 &&
            trt_abi_arg_count("kernel32", "IsDBCSLeadByte") == 1,
        "run96 x86 arity exact for Outlast APIs");

  auto check_ver = resolve_fn<int(TRT_GUEST_ABI*)(u32, u32)>(
      "d3dx11_43.dll", "D3DX11CheckVersion");
  check(check_ver && check_ver(43, 43) == 1 && check_ver(47, 47) == 1 &&
            check_ver(99, 99) == 0,
        "run96 D3DX11CheckVersion accepts 43/47, rejects newer");
  auto set_cb_w = resolve_fn<u32(TRT_GUEST_ABI*)(void*, void*)>(
      "wininet.dll", "InternetSetStatusCallbackW");
  check(set_cb_w && set_cb_w(nullptr, nullptr) == 0,
        "run96 InternetSetStatusCallbackW bad handle fails named");
  auto is_bad_read = resolve_fn<int(TRT_GUEST_ABI*)(const void*, u64)>(
      "kernel32.dll", "IsBadReadPtr");
  auto is_bad_code = resolve_fn<int(TRT_GUEST_ABI*)(const void*)>(
      "kernel32.dll", "IsBadCodePtr");
  char stack_buf[64] = {};
  check(is_bad_read && is_bad_read(stack_buf, sizeof(stack_buf)) == 0 &&
            is_bad_read(nullptr, 8) == 1 &&
            is_bad_read((const void*)(uintptr_t)0x1000, 8) == 1,
        "run96 IsBadReadPtr probes without faulting");
  check(is_bad_code && is_bad_code((const void*)&test_run96_outlast) == 0 &&
            is_bad_code(nullptr) == 1,
        "run96 IsBadCodePtr probes without faulting");
  auto is_dbcs = resolve_fn<int(TRT_GUEST_ABI*)(u8)>("kernel32.dll",
                                                     "IsDBCSLeadByte");
  check(is_dbcs && is_dbcs(0x82) == 0, "run96 IsDBCSLeadByte single-byte CP");
  check(trt_resolve_module(nullptr, "kernel32.dll", "__chkstk", 0) != nullptr,
        "run96 kernel32 __chkstk resolves");
  auto trace_msg = resolve_fn<u32(TRT_GUEST_ABI*)(u64, u32, const void*, u16)>(
      "advapi32.dll", "TraceMessage");
  check(trace_msg && trace_msg(0, 0, nullptr, 0) == 0,
        "run96 TraceMessage drops with no session, succeeds");

  // CRT semantics, not just resolution.
  auto itoa_fn = resolve_fn<char*(TRT_GUEST_ABI*)(i32, char*, i32)>(
      "msvcrt.dll", "_itoa");
  char num[40] = {};
  check(itoa_fn && strcmp(itoa_fn(-12345, num, 10), "-12345") == 0 &&
            strcmp(itoa_fn(255, num, 16), "ff") == 0,
        "run96 _itoa decimal and hex");
  auto atol_fn = resolve_fn<i32(TRT_GUEST_ABI*)(const char*)>("msvcrt.dll",
                                                              "atol");
  check(atol_fn && atol_fn("  -42x") == -42, "run96 atol parses");
  auto modff_fn = resolve_fn<float(TRT_GUEST_ABI*)(float, float*)>(
      "msvcrt.dll", "modff");
  float ip = 0;
  check(modff_fn && modff_fn(3.25f, &ip) == 0.25f && ip == 3.0f,
        "run96 modff splits");
  auto controlfp_s = resolve_fn<i32(TRT_GUEST_ABI*)(u32*, u32, u32)>(
      "msvcrt.dll", "_controlfp_s");
  u32 cur = 0;
  check(controlfp_s && controlfp_s(&cur, 0x00000300u, 0x00000300u) == 0 &&
            (cur & 0x300u) == 0x300u &&
            controlfp_s(&cur, 0, 0xdead0000u) != 0,
        "run96 _controlfp_s stores masked bits, rejects bad mask");
  auto config_locale = resolve_fn<i32(TRT_GUEST_ABI*)(i32)>(
      "msvcrt.dll", "_configthreadlocale");
  check(config_locale && config_locale(1) == 2 && config_locale(2) == 1 &&
            config_locale(9) == -1,
        "run96 _configthreadlocale returns previous mode");
  auto xcpt_filter = resolve_fn<i32(TRT_GUEST_ABI*)(u32, void*)>(
      "msvcrt.dll", "_XcptFilter");
  check(xcpt_filter && xcpt_filter(0xC0000005u, nullptr) == 1 &&
            xcpt_filter(0xE06D7363u, nullptr) == 0,
        "run96 _XcptFilter executes handler for AV, searches for C++ EH");
  auto isatty_fn = resolve_fn<i32(TRT_GUEST_ABI*)(i32)>("msvcrt.dll",
                                                         "_isatty");
  check(isatty_fn && isatty_fn(1) == 1 && isatty_fn(9999) == 0,
        "run96 _isatty console fd vs bad fd");
  auto ctime_fn = resolve_fn<char*(TRT_GUEST_ABI*)(const i64*)>("msvcrt.dll",
                                                                "ctime");
  i64 epoch = 0;
  char* ct = ctime_fn ? ctime_fn(&epoch) : nullptr;
  check(ct && strstr(ct, "1970") && ct[strlen(ct) - 1] == '\n',
        "run96 ctime formats epoch");
  auto wfullpath = resolve_fn<u16*(TRT_GUEST_ABI*)(u16*, const u16*, u64)>(
      "msvcrt.dll", "_wfullpath");
  const u16 rel[] = {'s', 'u', 'b', '\\', '.', '.', '\\', 'x', '.', 't', 'x',
                     't', 0};
  u16 full[512] = {};
  check(wfullpath && wfullpath(full, rel, 512) == full && full[1] == ':' &&
            full[2] == '\\',
        "run96 _wfullpath absolutizes and collapses ..");
  // Data exports point at live bridge state.
  void* iob = trt_resolve_module(nullptr, "msvcrt.dll", "_iob", 0);
  void* iob_func = trt_resolve_module(nullptr, "msvcrt.dll", "__iob_func", 0);
  check(iob && iob_func &&
            iob == ((void* (TRT_GUEST_ABI*)(void))iob_func)(),
        "run96 _iob data export is the __iob_func array");
  void** pioinfo = (void**)trt_resolve_module(nullptr, "msvcrt.dll",
                                              "__pioinfo", 0);
  check(pioinfo && pioinfo[0] && *(i64*)pioinfo[0] == -2,
        "run96 __pioinfo records exist with no OS handle");
  i32* mb_cur_max = (i32*)trt_resolve_module(nullptr, "msvcrt.dll",
                                             "__mb_cur_max", 0);
  check(mb_cur_max && *mb_cur_max == 1, "run96 __mb_cur_max is 1 (C locale)");
  // x64 std::exception object round-trip.
  struct exc64 { void* vtbl; const char* what; i32 do_free; i32 pad; };
  const char* msg = "outlast boom";
  exc64 e{};
  auto exc_ctor = resolve_fn<void*(TRT_GUEST_ABI*)(void*, const char* const*,
                                                   i32)>(
      "msvcrt.dll", "??0exception@@QEAA@AEBQEBDH@Z");
  auto exc_what = resolve_fn<const char*(TRT_GUEST_ABI*)(void*)>(
      "msvcrt.dll", "?what@exception@@UEBAPEBDXZ");
  check(exc_ctor && exc_what && exc_ctor(&e, &msg, 0) == &e &&
            strcmp(exc_what(&e), "outlast boom") == 0,
        "run96 x64 std::exception ctor/what round-trip");
}


static void test_run105_gmod_tools_user32() {
  // Garry's Mod tools (dmxedit/vbsp/hlmv, 0.2.51.0) returned code 19
  // naming GetDlgItemInt/SetDlgItemInt, Begin/Defer/EndDeferWindowPos,
  // Create/Destroy/TranslateAccelerator and ModifyMenuA os-fallback.
  struct named { const char* name; };
  const named names[] = {
      {"GetDlgItemInt"}, {"SetDlgItemInt"}, {"BeginDeferWindowPos"},
      {"DeferWindowPos"}, {"EndDeferWindowPos"},
      {"CreateAcceleratorTableA"}, {"CreateAcceleratorTableW"},
      {"DestroyAcceleratorTable"}, {"TranslateAcceleratorA"},
      {"TranslateAcceleratorW"}, {"ModifyMenuA"}, {"ModifyMenuW"},
  };
  bool all = true;
  for (const named& n : names)
    if (!trt_resolve_module(nullptr, "user32.dll", n.name, 0)) all = false;
  check(all, "run105 Garry's Mod tool USER32 surface resolves from bridge");
  check(trt_abi_arg_count("user32", "GetDlgItemInt") == 4 &&
            trt_abi_arg_count("user32", "SetDlgItemInt") == 4 &&
            trt_abi_arg_count("user32", "BeginDeferWindowPos") == 1 &&
            trt_abi_arg_count("user32", "DeferWindowPos") == 8 &&
            trt_abi_arg_count("user32", "EndDeferWindowPos") == 1 &&
            trt_abi_arg_count("user32", "CreateAcceleratorTableA") == 2 &&
            trt_abi_arg_count("user32", "DestroyAcceleratorTable") == 1 &&
            trt_abi_arg_count("user32", "TranslateAcceleratorA") == 3 &&
            trt_abi_arg_count("user32", "ModifyMenuA") == 5,
        "run105 x86 arity exact");

  auto set_int = resolve_fn<int(TRT_GUEST_ABI*)(void*, int, u32, int)>(
      "user32.dll", "SetDlgItemInt");
  auto get_int = resolve_fn<u32(TRT_GUEST_ABI*)(void*, int, int*, int)>(
      "user32.dll", "GetDlgItemInt");
  if (set_int && get_int) {
    void* dlg = (void*)(uintptr_t)0x105000;
    int translated = -1;
    check(get_int(dlg, 7, &translated, 1) == 0 && translated == 0,
          "run105 GetDlgItemInt unset id fails translation");
    check(set_int(dlg, 7, (u32)-42, 1) == 1 &&
              get_int(dlg, 7, &translated, 1) == (u32)-42 && translated == 1,
          "run105 Set/GetDlgItemInt signed round-trip");
    check(set_int(dlg, 8, 4000000000u, 0) == 1 &&
              get_int(dlg, 8, &translated, 0) == 4000000000u &&
              translated == 1,
          "run105 Set/GetDlgItemInt unsigned round-trip");
    check(set_int(nullptr, 7, 1, 1) == 0 &&
              get_int(nullptr, 7, &translated, 1) == 0 && translated == 0,
          "run105 DlgItemInt null dialog fails");
  }

  auto begin_defer = resolve_fn<void*(TRT_GUEST_ABI*)(int)>(
      "user32.dll", "BeginDeferWindowPos");
  auto defer = resolve_fn<void*(TRT_GUEST_ABI*)(void*, void*, void*, i32, i32,
                                                i32, i32, u32)>(
      "user32.dll", "DeferWindowPos");
  auto end_defer = resolve_fn<int(TRT_GUEST_ABI*)(void*)>(
      "user32.dll", "EndDeferWindowPos");
  auto create_wnd = resolve_fn<void*(TRT_GUEST_ABI*)(
      u32, const u16*, const u16*, u32, i32, i32, i32, i32, void*, void*,
      void*, void*)>("user32.dll", "CreateWindowExW");
  auto get_rect = resolve_fn<int(TRT_GUEST_ABI*)(void*, i32*)>(
      "user32.dll", "GetWindowRect");
  if (begin_defer && defer && end_defer && create_wnd && get_rect) {
    static const u16 k_cls[] = {'S', 'T', 'A', 'T', 'I', 'C', 0};
    static const u16 k_title[] = {'R', 'u', 'n', '1', '0', '5', 0};
    void* hwnd = create_wnd(0, k_cls, k_title, 0x00CF0000u, 0, 0, 320, 200,
                            nullptr, nullptr, nullptr, nullptr);
    void* hdwp = begin_defer(2);
    check(hdwp != nullptr && begin_defer(-1) == nullptr,
          "run105 BeginDeferWindowPos allocates, rejects negative");
    if (hwnd && hdwp) {
      check(defer(hdwp, hwnd, nullptr, 10, 20, 100, 50, 0) == hdwp &&
                defer(hdwp, hwnd, nullptr, 30, 40, 111, 55, 0) == hdwp,
            "run105 DeferWindowPos coalesces repeat window entries");
      i32 rc[4] = {};
      check(end_defer(hdwp) == 1 && get_rect(hwnd, rc) != 0 &&
                rc[0] == 30 && rc[1] == 40 && rc[2] == 30 + 111 &&
                rc[3] == 40 + 55,
            "run105 EndDeferWindowPos applies the coalesced move");
    }
    check(end_defer(nullptr) == 0 && defer(nullptr, hwnd, nullptr, 0, 0, 0,
                                           0, 0) == nullptr,
          "run105 defer family rejects null batch");
  }

  auto create_accel = resolve_fn<void*(TRT_GUEST_ABI*)(const void*, int)>(
      "user32.dll", "CreateAcceleratorTableA");
  auto destroy_accel = resolve_fn<int(TRT_GUEST_ABI*)(void*)>(
      "user32.dll", "DestroyAcceleratorTable");
  auto translate_accel = resolve_fn<int(TRT_GUEST_ABI*)(void*, void*,
                                                        const void*)>(
      "user32.dll", "TranslateAcceleratorA");
  auto peek = resolve_fn<int(TRT_GUEST_ABI*)(void*, void*, u32, u32, u32)>(
      "user32.dll", "PeekMessageW");
  if (create_accel && destroy_accel && translate_accel && peek) {
    // ACCEL[2] packed 6 bytes each: {FVIRTKEY, VK_F1, 43}, {0, 'x', 44}.
    const u8 accels[12] = {0x01, 0, 0x70, 0, 43, 0, 0x00, 0, 'x', 0, 44, 0};
    void* table = create_accel(accels, 2);
    check(table != nullptr && create_accel(nullptr, 1) == nullptr &&
              create_accel(accels, 0) == nullptr,
          "run105 CreateAcceleratorTable copies entries, rejects bad input");
    void* hwnd = (void*)(uintptr_t)0x105001;
    struct msg_view { u64 hwnd; u32 message; u32 pad; u64 wparam; i64 lparam;
                      u32 time; i32 pt[2]; };
    msg_view key{(u64)(uintptr_t)hwnd, 0x0100u, 0, 0x70u, 0, 0, {0, 0}};
    msg_view wrong{(u64)(uintptr_t)hwnd, 0x0100u, 0, 0x71u, 0, 0, {0, 0}};
    check(table && translate_accel(hwnd, table, &wrong) == 0 &&
              translate_accel(hwnd, table, &key) == 1,
          "run105 TranslateAccelerator matches FVIRTKEY entry only");
    msg_view out{};
    bool got_command = false;
    for (int i = 0; i < 16 && peek(&out, hwnd, 0, 0, 1); ++i)
      if (out.message == 0x0111u && (out.wparam & 0xFFFFu) == 43 &&
          (out.wparam >> 16) == 1)
        got_command = true;
    check(got_command,
          "run105 TranslateAccelerator posts WM_COMMAND cmd=43 accel=1");
    check(destroy_accel(table) == 1 && destroy_accel(nullptr) == 0,
          "run105 DestroyAcceleratorTable frees, rejects null");
  }

  auto modify_menu = resolve_fn<int(TRT_GUEST_ABI*)(void*, u32, u32, u64,
                                                    const char*)>(
      "user32.dll", "ModifyMenuA");
  if (modify_menu) {
    auto issued_menu = create_test_menu(true);
    check(modify_menu(issued_menu, 0, 0, 9, "Open") == 1,
          "run105 ModifyMenuA accepts a menu handle we issued");
    auto id=resolve_fn<u32(TRT_GUEST_ABI*)(void*,int)>("user32.dll","GetMenuItemID");
    auto text=resolve_fn<int(TRT_GUEST_ABI*)(void*,u32,u16*,int,u32)>("user32.dll","GetMenuStringW");
    auto state=resolve_fn<u32(TRT_GUEST_ABI*)(void*,u32,u32)>("user32.dll","GetMenuState");
    auto load=resolve_fn<void*(TRT_GUEST_ABI*)(const u16*)>("user32.dll","LoadMenuIndirectW");
    auto sub=resolve_fn<void*(TRT_GUEST_ABI*)(void*,int)>("user32.dll","GetSubMenu");
    auto destroy=resolve_fn<int(TRT_GUEST_ABI*)(void*)>("user32.dll","DestroyMenu");
    u16 label[3]={};
    check(id && text && id(issued_menu,0)==9 && text(issued_menu,9,label,3,0)==2 &&
          label[0]=='O' && label[1]=='p' && !label[2], "menu item ID and truncated UTF16 text");
    const u16 templ[]={0,0,0x90,'A',0,0x88,17,'B',0};
    void* root=load ? load(templ) : nullptr;
    void* popup=root && sub ? sub(root,0) : nullptr;
    check(popup && id && state && id(root,0)==~0u && id(popup,0)==17 &&
          state(popup,17,0)==8 && state(root,0,0x400)==0x110,
          "standard indirect menu parses nested checked command");
    check(root && destroy && id && destroy(root) && id(popup,0)==~0u &&
          trt_GetLastError()==1401,"destroy parent releases submenu");
    x86_context ctx{};
    x86_cpu_init(&ctx);
    if (!x86_mem_commit(&ctx,0x10000,0x10000)) {
      ctx.regs.esp=0x1f000;
      auto call_menu=[&](const char* symbol,std::initializer_list<u32> args) -> u32 {
        auto target=resolve_fn<void*>("user32.dll",symbol);
        u32 va=trt_pe32_bind_dynamic("user32",symbol,0,target);
        if (!target || !trt_pe32_is_trap(va)) return ~0u;
        u32 esp=ctx.regs.esp+4;
        for (auto value:args) { x86_mem_write32(&ctx,esp,value); esp+=4; }
        int n=-1,caller=-1;
        u32 rc=x86_dispatch_import(&ctx,(va-TRT_PE32_TRAP_BASE)/4,"user32",symbol,&n,&caller);
        check(n==(int)args.size() && caller==0,"menu trap stdcall arity");
        return rc;
      };
      u32 menu=(u32)(uintptr_t)issued_menu;
      memcpy(ctx.mem.base+0x10000,"File",5);
      check(call_menu("ModifyMenuA",{menu,9,0,10,0x10000})==1 &&
            call_menu("GetMenuStringW",{menu,10,0x11000,5,0})==4 &&
            !memcmp(ctx.mem.base+0x11000,u"File",10),"PE32 menu reads and writes translated strings");
      check(call_menu("GetMenuStringW",{menu,10,0xfffffffeu,5,0})==0 &&
            ctx.last_error==87,"menu buffer cannot cross end of arena");
      memcpy(ctx.mem.base+0x11000,"abc",4);
      check(call_menu("OemToCharA",{0x11000,0x12000})==1 &&
            !memcmp(ctx.mem.base+0x12000,"abc",4),"PE32 translates both OEM pointers");
      memset(ctx.mem.base+0x11000,0,32);
      ctx.mem.base[0x11008]=0xff; ctx.mem.base[0x11009]=0xff;  // cdit=65535
      check(call_menu("DialogBoxIndirectParamA",{0,0x11000,0,0,0})==~0u &&
            ctx.last_error==87,"malformed DLGTEMPLATE -> -1, never an OK click");
      check(call_menu("SetLastErrorEx",{42,0})==0 && ctx.last_error==42,
            "PE32 SetLastErrorEx updates interpreter thread state");
    } else check(false,"PE32 menu test memory");
    x86_cpu_reset(&ctx);
    if (destroy) destroy(issued_menu);
    check(modify_menu((void*)(uintptr_t)0x80004, 0, 0, 9, "Open") == 0 &&
              trt_GetLastError() == 1401,
          "run105 ModifyMenuA unknown handle is ERROR_INVALID_MENU_HANDLE");
  }
  // Keep creation messages separate from the accelerator queue above.
  if (create_wnd) {
    static const u16 child_cls[] = {'S','T','A','T','I','C',0};
    void* hwnd = create_wnd(0,child_cls,child_cls,0,0,0,80,40,nullptr,nullptr,nullptr,nullptr);
    auto set=resolve_fn<int(TRT_GUEST_ABI*)(void*,int,const u32*,int)>("user32.dll","SetScrollInfo");
    auto get=resolve_fn<int(TRT_GUEST_ABI*)(void*,int,u32*)>("user32.dll","GetScrollInfo");
    auto pos=resolve_fn<int(TRT_GUEST_ABI*)(void*,int,int,int)>("user32.dll","SetScrollPos");
    auto info=resolve_fn<int(TRT_GUEST_ABI*)(void*,u32*)>("user32.dll","GetWindowInfo");
    u32 values[]={28,7,2,99,10,500,0}, query[]={28,23,0,0,0,0,0}, win[15]={60};
    check(set && get && pos && set(hwnd,1,values,0)==90 && pos(hwnd,1,-1,0)==90 &&
          get(hwnd,1,query) && query[2]==2 && query[3]==99 && query[4]==10 && query[5]==2 &&
          query[6]==2 && !get(hwnd,8,query),"scroll range clamps thumb to page and minimum");
    check(info && info(hwnd,win) && win[3]==80 && win[4]==40 && win[7]==80 &&
          win[8]==40,"borderless window info uses real window size");
    void* child = create_wnd(0,child_cls,child_cls,0x40000000,0,0,20,10,hwnd,(void*)107,nullptr,nullptr);
    auto join=resolve_fn<void*(TRT_GUEST_ABI*)(void*)>("user32.dll","SetClipboardViewer");
    auto leave=resolve_fn<int(TRT_GUEST_ABI*)(void*,void*)>("user32.dll","ChangeClipboardChain");
    check(join && leave && !join(hwnd) && join(child)==hwnd &&
          leave(child,hwnd) && leave(hwnd,nullptr),"clipboard viewer chain links and unlinks two windows");
    auto control_id = resolve_fn<int(TRT_GUEST_ABI*)(void*)>("user32.dll","GetDlgCtrlID");
    check(control_id && child && control_id(child)==107 && !control_id(nullptr) &&
          trt_GetLastError()==1400, "child creation carries control ID, invalid handle rejected");
  }
}


static void test_run107_isaac_crt() {
  // Binding of Isaac Rebirth (0.2.52.0) returned code 0, 0 presents,
  // naming 38 imports. 31 already dispatch in the PE32 trap lane
  // (VCRUNTIME140 _except_handler4_common/_setjmp3, api-ms-win-crt-math
  // _libm_sse2_*_precise/_CI*, MSVCP140 streambuf/ios surface). The 7
  // genuinely absent: MSVCP140 istream>>unsigned __int64,
  // ostream<<unsigned long, _Xout_of_range, and msvcrt exception@@
  // ctor/copy/dtor/what (older mangling, no @std).
  x86_context ctx{};
  x86_cpu_init(&ctx);
  check(x86_mem_commit(&ctx, 0x00010000u, 0x90000u) == 0, "run107 guest commit");
  ctx.seh_sentinel = 0x00010FF0u;
  x86_mem_write8(&ctx, ctx.seh_sentinel, 0xF4u);
  ctx.regs.fs_base = 0x00030000u;
  x86_mem_write32(&ctx, ctx.regs.fs_base, 0xFFFFFFFFu);
  ctx.running = 1;
  int on = -1, oc = -1;
  auto call = [&](const char* mod, const char* sym, uint32_t self_va,
                  const uint32_t* a, int n) -> uint32_t {
    ctx.regs.ecx = self_va;
    ctx.regs.esp = 0x0003F000u;
    x86_mem_write32(&ctx, ctx.regs.esp, 0x00010500u);
    for (int i = 0; i < n; ++i)
      x86_mem_write32(&ctx, ctx.regs.esp + 4u + static_cast<uint32_t>(i * 4), a[i]);
    return x86_dispatch_import(&ctx, -1, mod, sym, &on, &oc);
  };

  // msvcrt exception@@: default ctor -> what() fallback, copy, dtors.
  const uint32_t exc = 0x00015000u, exc2 = 0x00015020u;
  check(call("msvcrt.dll", "??0exception@@QAE@XZ", exc, nullptr, 0) == exc &&
            on == 0 && oc == 0,
        "run107 msvcrt exception@@ default ctor thiscall");
  const uint32_t what = call("msvcrt.dll", "?what@exception@@UBEPBDXZ", exc, nullptr, 0);
  check(what && strcmp(reinterpret_cast<const char*>(ctx.mem.base + what),
                       "Unknown exception") == 0,
        "run107 msvcrt exception@@ what fallback");
  check(call("msvcrt.dll", "??0exception@@QAE@ABV0@@Z", exc2, &exc, 1) == exc2 &&
            on == 1 && oc == 0,
        "run107 msvcrt exception@@ copy ctor");
  call("msvcrt.dll", "??1exception@@UAE@XZ", exc, nullptr, 0);
  call("msvcrt.dll", "??1exception@@UAE@XZ", exc2, nullptr, 0);
  check(ctx.running == 1, "run107 msvcrt exception@@ dtors keep guest running");

  // MSVCP140 streams: istream >> unsigned __int64 (max value), ostream << ulong.
  const uint32_t sb = 0x00020000u, wbuf = 0x00020200u, rbuf = 0x00020300u;
  const uint32_t is = 0x00020600u, os = 0x00020700u, dst = 0x00020800u;
  check(call("msvcp140.dll", "??0?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAE@XZ",
             sb, nullptr, 0) == sb,
        "run107 streambuf ctor");
  const char in_txt[] = "18446744073709551615";
  memcpy(ctx.mem.base + rbuf, in_txt, sizeof(in_txt));
  uint32_t ga[3] = {rbuf, rbuf, rbuf + static_cast<uint32_t>(sizeof(in_txt) - 1)};
  call("msvcp140.dll", "?setg@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEXPAD00@Z",
       sb, ga, 3);
  uint32_t ia[3] = {sb, 0u, 1u};
  check(call("msvcp140.dll",
             "??0?$basic_istream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z",
             is, ia, 3) == is,
        "run107 istream ctor");
  x86_mem_write32(&ctx, dst, 0u);
  x86_mem_write32(&ctx, dst + 4u, 0u);
  check(call("msvcp140.dll", "??5?$basic_istream@DU?$char_traits@D@std@@@std@@QAEAAV01@AA_K@Z",
             is, &dst, 1) == is && on == 1 && oc == 0,
        "run107 istream>>unsigned __int64 returns *this thiscall");
  u64 parsed = 0;
  memcpy(&parsed, ctx.mem.base + dst, 8);
  check(parsed == 0xffffffffffffffffULL,
        "run107 istream>>unsigned __int64 parses 2^64-1");

  uint32_t pa[3] = {wbuf, wbuf, wbuf + 64u};
  call("msvcp140.dll", "?setp@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEXPAD00@Z",
       sb, pa, 3);
  memset(ctx.mem.base + wbuf, 0, 64);
  uint32_t oa[3] = {sb, 0u, 1u};
  check(call("msvcp140.dll",
             "??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z",
             os, oa, 3) == os,
        "run107 ostream ctor");
  uint32_t ul = 4000000000u;
  check(call("msvcp140.dll", "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@K@Z",
             os, &ul, 1) == os && on == 1 && oc == 0,
        "run107 ostream<<unsigned long returns *this thiscall");
  check(strcmp(reinterpret_cast<const char*>(ctx.mem.base + wbuf), "4000000000") == 0,
        "run107 ostream<<unsigned long prints full 32-bit value");

  // _Xout_of_range: cdecl, raises the MSVC C++ exception (guest halts
  // with no handler installed, like _Xlength_error).
  const uint32_t msg = 0x00020900u;
  memcpy(ctx.mem.base + msg, "run107", 7);
  call("msvcp140.dll", "?_Xout_of_range@std@@YAXPBD@Z", 0u, &msg, 1);
  check(on == 1 && oc == 1 && ctx.running == 0,
        "run107 _Xout_of_range cdecl raises C++ exception");
  x86_cpu_reset(&ctx);
}


// run108: Geometry Dash on 0.2.52.0 returned code 11, sole missing import
// MSVCP140 basic_istream::operator>>(ios_base manipulator) plus os-fallback
// Add/RemoveFontResourceW, SetFileAttributesA, WriteConsoleInputW. The
// manipulator was registered under a mangling missing one '@'
// (AEAV21@Z@Z) since run34, so it never matched a real import; the ostream
// twin (AEAV21@@Z@Z) is the correct form.
static void test_run108_geometrydash() {
  auto is_read_manip = resolve_fn<void*(TRT_GUEST_ABI*)(void*, void*)>(
      "msvcp140.dll",
      "??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@P6AAEAVios_base@1@AEAV21@@Z@Z");
  check(is_read_manip != nullptr,
        "run108 istream>>(ios_base manip) resolves under real mangling");

  const u16 font_w[] = {'f', 'o', 'n', 't', '.', 't', 't', 'f', 0};
  auto add_font_w = resolve_fn<int(TRT_GUEST_ABI*)(const u16*)>(
      "gdi32.dll", "AddFontResourceW");
  auto remove_font_w = resolve_fn<int(TRT_GUEST_ABI*)(const u16*)>(
      "gdi32.dll", "RemoveFontResourceW");
  auto add_font_a = resolve_fn<int(TRT_GUEST_ABI*)(const char*)>(
      "gdi32.dll", "AddFontResourceA");
  auto remove_font_a = resolve_fn<int(TRT_GUEST_ABI*)(const char*)>(
      "gdi32.dll", "RemoveFontResourceA");
  // fonts-ime-locale: a font file that does not exist now fails
  // honestly (was: success for any name). In the real game dir the
  // file exists via VFS and registers; see test_gdi.
  check(add_font_w && add_font_w(font_w) == 0,
        "run108 AddFontResourceW missing file -> 0");
  check(remove_font_w && remove_font_w(font_w) == 0,
        "run108 RemoveFontResourceW never-added -> FALSE");
  check(add_font_a && add_font_a("font.ttf") == 0,
        "run108 AddFontResourceA missing file -> 0");
  check(remove_font_a && remove_font_a("font.ttf") == 0,
        "run108 RemoveFontResourceA never-added -> FALSE");
  check(add_font_w && add_font_w(nullptr) == 0,
        "run108 AddFontResourceW null fails");

  auto set_attrs_a = resolve_fn<int(TRT_GUEST_ABI*)(const char*, u32)>(
      "kernel32.dll", "SetFileAttributesA");
  check(set_attrs_a && set_attrs_a("save.dat", 0x80) == 1,
        "run108 SetFileAttributesA");
  check(set_attrs_a && set_attrs_a(nullptr, 0x80) == 0,
        "run108 SetFileAttributesA null fails");

  auto write_input_w =
      resolve_fn<int(TRT_GUEST_ABI*)(void*, const void*, u32, u32*)>(
          "kernel32.dll", "WriteConsoleInputW");
  auto write_input_a =
      resolve_fn<int(TRT_GUEST_ABI*)(void*, const void*, u32, u32*)>(
          "kernel32.dll", "WriteConsoleInputA");
  u32 written = 99;
  check(write_input_w && write_input_w(nullptr, nullptr, 1, &written) == 0 &&
            written == 0,
        "run108 WriteConsoleInputW named failure, written=0");
  written = 99;
  check(write_input_a && write_input_a(nullptr, nullptr, 1, &written) == 0 &&
            written == 0,
        "run108 WriteConsoleInputA named failure, written=0");
}


// run111: horizon-launcher on 0.2.52.0 guest_exit code1, 16 os-fallback
// APIs; 3 were already bridged post-0.2.52, these 13 were absent on master.
static void test_run111_horizon() {
  // advapi32 RegOpenKeyTransactedW delegates to the hive open.
  auto reg_open_tx = resolve_fn<int(TRT_GUEST_ABI*)(u64, const u16*, u32, u32,
                                                     void**, void*, void*)>(
      "advapi32.dll", "RegOpenKeyTransactedW");
  check(reg_open_tx != nullptr, "run111 RegOpenKeyTransactedW resolves");
  void* hkey = nullptr;
  check(reg_open_tx &&
            reg_open_tx(0x80000002ULL /*HKEY_LOCAL_MACHINE*/, nullptr, 0, 0,
                        &hkey, nullptr, nullptr) == 0 &&
            hkey != nullptr,
        "run111 RegOpenKeyTransactedW opens HKLM root");

  // dwmapi DwmGetCompositionTimingInfo: 60Hz rates at SDK offsets.
  auto dwm_timing = resolve_fn<int(TRT_GUEST_ABI*)(u64, void*)>(
      "dwmapi.dll", "DwmGetCompositionTimingInfo");
  u8 timing[256] = {};
  const u32 cb = sizeof(timing);
  memcpy(timing, &cb, 4);
  u32 rate_num = 0, compose_num = 0;
  u64 period = 0;
  const int dwm_rc = dwm_timing ? dwm_timing(0, timing) : -1;
  memcpy(&rate_num, timing + 4, 4);
  memcpy(&period, timing + 16, 8);
  memcpy(&compose_num, timing + 24, 4);
  check(dwm_rc == 0 && rate_num == 60 && compose_num == 60 &&
            period == 1000000000ULL / 60,
        "run111 DwmGetCompositionTimingInfo 60Hz");
  check(dwm_timing && dwm_timing(0, nullptr) == (int)0x80070057,
        "run111 DwmGetCompositionTimingInfo null E_INVALIDARG");

  // kernel32 GetBinaryTypeW / memory / preferred UI languages.
  auto binary_type = resolve_fn<int(TRT_GUEST_ABI*)(const u16*, u32*)>(
      "kernel32.dll", "GetBinaryTypeW");
  u32 btype = 99;
  const u16 bat[] = {'r', 'u', 'n', '.', 'b', 'a', 't', 0};
  check(binary_type && binary_type(bat, &btype) == 1 && btype == 1,
        "run111 GetBinaryTypeW .bat is SCS_DOS_BINARY");
  const u16 missing[] = {'C', ':', '\\', 'n', 'o', 'p', 'e', '.', 'e', 'x',
                         'e', 0};
  check(binary_type && binary_type(missing, &btype) == 0,
        "run111 GetBinaryTypeW missing file fails");
  check(binary_type && binary_type(nullptr, &btype) == 0,
        "run111 GetBinaryTypeW null fails");

  auto phys_mem = resolve_fn<int(TRT_GUEST_ABI*)(u64*)>(
      "kernel32.dll", "GetPhysicallyInstalledSystemMemory");
  u64 kb = 0;
  check(phys_mem && phys_mem(&kb) == 1 && kb == 8ULL * 1024 * 1024,
        "run111 GetPhysicallyInstalledSystemMemory 8GiB in KB");
  check(phys_mem && phys_mem(nullptr) == 0,
        "run111 GetPhysicallyInstalledSystemMemory null fails");

  auto pref_langs = resolve_fn<int(TRT_GUEST_ABI*)(u32, u32*, u16*, u32*)>(
      "kernel32.dll", "GetUserPreferredUILanguages");
  u32 num = 0, size = 0;
  check(pref_langs && pref_langs(0x8, &num, nullptr, &size) == 0 &&
            num == 1 && size == 7,
        "run111 GetUserPreferredUILanguages size query");
  u16 lang_buf[8] = {};
  size = 8;
  check(pref_langs && pref_langs(0x8, &num, lang_buf, &size) == 1 &&
            lang_buf[0] == 'e' && lang_buf[1] == 'n' && lang_buf[5] == 0 &&
            lang_buf[6] == 0,
        "run111 GetUserPreferredUILanguages en-US double-null");
  size = 8;
  check(pref_langs && pref_langs(0x4, &num, lang_buf, &size) == 1 &&
            lang_buf[0] == 0x0409 && lang_buf[1] == 0,
        "run111 GetUserPreferredUILanguages LANGID form");

  // ntdll named failures with iosb filled.
  struct iosb_t { u64 status; u64 info; };
  auto nt_cancel = resolve_fn<u32(TRT_GUEST_ABI*)(void*, void*, void*)>(
      "ntdll.dll", "NtCancelIoFileEx");
  iosb_t iosb{0, 99};
  check(nt_cancel && nt_cancel(nullptr, nullptr, &iosb) == 0xC0000008u &&
            iosb.status == 0xC0000008u && iosb.info == 0,
        "run111 NtCancelIoFileEx bad handle");
  auto nt_ioctl = resolve_fn<u32(TRT_GUEST_ABI*)(
      void*, void*, void*, void*, void*, u32, void*, u32, void*, u32)>(
      "ntdll.dll", "NtDeviceIoControlFile");
  iosb = {0, 99};
  check(nt_ioctl && nt_ioctl(nullptr, nullptr, nullptr, nullptr, &iosb,
                             0x1234, nullptr, 0, nullptr, 0) == 0xC0000008u,
        "run111 NtDeviceIoControlFile bad handle");
  auto nt_pipe = resolve_fn<u32(TRT_GUEST_ABI*)(
      void**, u32, void*, void*, u32, u32, u32, u32, u32, u32, u32, u32, u32,
      void*)>("ntdll.dll", "NtCreateNamedPipeFile");
  void* pipe_h = (void*)(uintptr_t)0xdead;
  iosb = {0, 99};
  check(nt_pipe && nt_pipe(&pipe_h, 0, nullptr, &iosb, 0, 0, 0, 0, 0, 0, 0, 0,
                           0, nullptr) == 0xC00000BBu &&
            pipe_h == nullptr && iosb.status == 0xC00000BBu,
        "run111 NtCreateNamedPipeFile STATUS_NOT_SUPPORTED");

  // shell32 desktop folder IShellFolder + Explorer-open named failure.
  auto get_desktop = resolve_fn<int(TRT_GUEST_ABI*)(void**)>(
      "shell32.dll", "SHGetDesktopFolder");
  void* desktop = nullptr;
  check(get_desktop && get_desktop(&desktop) == 0 && desktop != nullptr,
        "run111 SHGetDesktopFolder returns object");
  check(get_desktop && get_desktop(nullptr) == (int)0x80070057,
        "run111 SHGetDesktopFolder null E_INVALIDARG");
  if (desktop) {
    void** vt = *(void***)desktop;
    using qi_fn = u32(TRT_GUEST_ABI*)(void*, const void*, void**);
    using parse_fn = int(TRT_GUEST_ABI*)(void*, void*, void*, const u16*,
                                         u32*, void**, u32*);
    using name_fn = int(TRT_GUEST_ABI*)(void*, const void*, u32, void*);
    auto qi = (qi_fn)vt[0];
    static const u8 iid_shell_folder[16] = {0xE6, 0x14, 0x02, 0x00, 0, 0, 0, 0,
                                            0xC0, 0, 0, 0, 0, 0, 0, 0x46};
    void* again = nullptr;
    check(qi(desktop, iid_shell_folder, &again) == 0 && again == desktop,
          "run111 desktop QueryInterface IShellFolder");
    auto parse = (parse_fn)vt[3];
    const u16 game_path[] = {'C', ':', '\\', 'g', 'a', 'm', 'e', 0};
    void* pidl = nullptr;
    u32 eaten = 0;
    check(parse(desktop, nullptr, nullptr, game_path, &eaten, &pidl,
                nullptr) == 0 &&
              pidl != nullptr && eaten == 7,
          "run111 desktop ParseDisplayName");
    auto display_name = (name_fn)vt[11];
    u8 strret[16] = {};
    check(pidl && display_name(desktop, pidl, 0, strret) == 0,
          "run111 desktop GetDisplayNameOf");
    u16* ole_str = nullptr;
    memcpy(&ole_str, strret + 8, sizeof(ole_str));
    check(ole_str && ole_str[0] == 'C' && ole_str[3] == 'g',
          "run111 desktop GetDisplayNameOf path round-trips");
    free(ole_str);
    free(pidl);
  }
  auto open_select = resolve_fn<int(TRT_GUEST_ABI*)(const void*, u32,
                                                     const void**, u32)>(
      "shell32.dll", "SHOpenFolderAndSelectItems");
  check(open_select && open_select(nullptr, 0, nullptr, 0) == (int)0x80004001,
        "run111 SHOpenFolderAndSelectItems E_NOTIMPL named");

  // user32 clipboard name W + suspend/resume token round-trip.
  auto clip_name_w = resolve_fn<int(TRT_GUEST_ABI*)(u32, u16*, int)>(
      "user32.dll", "GetClipboardFormatNameW");
  u16 clip_buf[32] = {};
  check(clip_name_w && clip_name_w(13, clip_buf, 32) == 14 &&
            clip_buf[0] == 'C' && clip_buf[3] == 'U',
        "run111 GetClipboardFormatNameW CF_UNICODETEXT");
  auto reg_suspend = resolve_fn<void*(TRT_GUEST_ABI*)(void*, u32)>(
      "user32.dll", "RegisterSuspendResumeNotification");
  auto unreg_suspend = resolve_fn<int(TRT_GUEST_ABI*)(void*)>(
      "user32.dll", "UnregisterSuspendResumeNotification");
  void* reg = reg_suspend ? reg_suspend((void*)(uintptr_t)0x1234, 0) : nullptr;
  check(reg != nullptr, "run111 RegisterSuspendResumeNotification token");
  check(unreg_suspend && unreg_suspend(reg) == 1,
        "run111 UnregisterSuspendResumeNotification accepts token");
  check(unreg_suspend && unreg_suspend(nullptr) == 0,
        "run111 UnregisterSuspendResumeNotification null fails");
  check(reg_suspend && reg_suspend(nullptr, 0) == nullptr,
        "run111 RegisterSuspendResumeNotification null recipient fails");
}


// run113: Portal/Source-tools (20 records, 70 os-fallback APIs) + Coffin of
// Andy and Leyley (14 APIs, already bridged in run102 post-0.2.52).
static void test_run113_portal_coffin() {
  // Non-CRT Win32 names observed in PE32 execution-stop reports.
  // Validate lookup and stack contracts separately from the behavior checks.
  static const struct { const char* module; const char* name; } stop_imports[] = {
      {"advapi32.dll", "GetKernelObjectSecurity"},
      {"advapi32.dll", "ImpersonateNamedPipeClient"},
      {"advapi32.dll", "SetKernelObjectSecurity"},
      {"comctl32.dll", "ImageList_AddMasked"},
      {"dbghelp.dll", "SymGetSearchPathW"},
      {"dbghelp.dll", "SymSetSearchPathW"},
      {"gdi32.dll", "CreateDIBitmap"},
      {"gdi32.dll", "CreateHalftonePalette"},
      {"gdi32.dll", "CreateHatchBrush"},
      {"gdi32.dll", "DPtoLP"},
      {"gdi32.dll", "GetCharacterPlacementA"},
      {"gdi32.dll", "GetClipRgn"},
      {"gdi32.dll", "GetFontLanguageInfo"},
      {"gdi32.dll", "GetGlyphOutlineA"},
      {"gdi32.dll", "GetNearestPaletteIndex"},
      {"gdi32.dll", "GetSystemPaletteEntries"},
      {"gdi32.dll", "LPtoDP"},
      {"gdi32.dll", "SetROP2"},
      {"kernel32.dll", "CopyFileA"},
      {"kernel32.dll", "CreateRemoteThread"},
      {"kernel32.dll", "GetComputerNameExW"},
      {"kernel32.dll", "GetPrivateProfileIntW"},
      {"kernel32.dll", "GetPrivateProfileSectionNamesW"},
      {"kernel32.dll", "GetPrivateProfileStringA"},
      {"kernel32.dll", "GetPrivateProfileStringW"},
      {"kernel32.dll", "GetShortPathNameA"},
      {"kernel32.dll", "GlobalAddAtomW"},
      {"kernel32.dll", "GlobalDeleteAtom"},
      {"kernel32.dll", "IsBadCodePtr"},
      {"kernel32.dll", "IsBadReadPtr"},
      {"kernel32.dll", "IsBadWritePtr"},
      {"kernel32.dll", "IsDBCSLeadByte"},
      {"kernel32.dll", "QueryDosDeviceW"},
      {"kernel32.dll", "RemoveDirectoryA"},
      {"kernel32.dll", "SetFileAttributesA"},
      {"kernel32.dll", "WritePrivateProfileStringA"},
      {"kernel32.dll", "lstrcatA"},
      {"kernel32.dll", "lstrcatW"},
      {"kernel32.dll", "lstrcpyW"},
      {"kernel32.dll", "lstrcpynA"},
      {"psapi.dll", "GetPerformanceInfo"},
      {"psapi.dll", "QueryWorkingSetEx"},
      {"shell32.dll", "SHBrowseForFolderA"},
      {"user32.dll", "BeginDeferWindowPos"},
      {"user32.dll", "ChangeClipboardChain"},
      {"user32.dll", "CloseDesktop"},
      {"user32.dll", "CloseWindowStation"},
      {"user32.dll", "CreateDesktopW"},
      {"user32.dll", "CreateDialogIndirectParamA"},
      {"user32.dll", "CreateDialogIndirectParamW"},
      {"user32.dll", "CreateWindowStationW"},
      {"user32.dll", "DefFrameProcA"},
      {"user32.dll", "DefFrameProcW"},
      {"user32.dll", "DefMDIChildProcA"},
      {"user32.dll", "DefMDIChildProcW"},
      {"user32.dll", "DeferWindowPos"},
      {"user32.dll", "DialogBoxIndirectParamA"},
      {"user32.dll", "DrawEdge"},
      {"user32.dll", "DrawFocusRect"},
      {"user32.dll", "DrawTextExA"},
      {"user32.dll", "DrawTextExW"},
      {"user32.dll", "EndDeferWindowPos"},
      {"user32.dll", "ExitWindowsEx"},
      {"user32.dll", "GetDlgCtrlID"},
      {"user32.dll", "GetMenuItemID"},
      {"user32.dll", "GetMenuState"},
      {"user32.dll", "GetMenuStringW"},
      {"user32.dll", "GetScrollInfo"},
      {"user32.dll", "GetScrollPos"},
      {"user32.dll", "GetTabbedTextExtentW"},
      {"user32.dll", "GetWindowInfo"},
      {"user32.dll", "LoadBitmapA"},
      {"user32.dll", "LoadMenuIndirectW"},
      {"user32.dll", "LoadStringA"},
      {"user32.dll", "LoadStringW"},
      {"user32.dll", "MessageBeep"},
      {"user32.dll", "ModifyMenuW"},
      {"user32.dll", "OemToCharA"},
      {"user32.dll", "ScrollWindow"},
      {"user32.dll", "SetClipboardViewer"},
      {"user32.dll", "SetDlgItemInt"},
      {"user32.dll", "SetLastErrorEx"},
      {"user32.dll", "SetMenuInfo"},
      {"user32.dll", "SetScrollInfo"},
      {"user32.dll", "SetScrollPos"},
      {"user32.dll", "SetScrollRange"},
      {"user32.dll", "TranslateMDISysAccel"},
      {"user32.dll", "keybd_event"},
  };
  for (const auto& api : stop_imports) {
    std::string label = std::string("PE32 stop import ") + api.module + "!" + api.name;
    check(trt_module_query(api.module,api.name) &&
          resolve_fn<void*>(api.module,api.name) && trt_abi_arg_count(api.module,api.name)>=0,
          label.c_str());
  }
  // Coffin surface resolves (run102 bridge, present on master).
  check(resolve_fn<void*>("advapi32.dll", "GetKernelObjectSecurity") &&
            resolve_fn<void*>("user32.dll", "CreateDesktopW") &&
            resolve_fn<void*>("psapi.dll", "GetPerformanceInfo") &&
            resolve_fn<void*>("dbghelp.dll", "SymGetSearchPathW") &&
            resolve_fn<void*>("kernel32.dll", "CreateRemoteThread"),
        "run113 Coffin os-fallback surface resolves");

  // GDI DC state.
  auto create_dc = resolve_fn<void*(TRT_GUEST_ABI*)(void*)>(
      "gdi32.dll", "CreateCompatibleDC");
  void* dc = create_dc ? create_dc(nullptr) : nullptr;
  check(dc != nullptr, "run113 CreateCompatibleDC");
  {
    auto remove_a = resolve_fn<int(TRT_GUEST_ABI*)(const char*)>("kernel32.dll","RemoveDirectoryA");
    check(remove_a && !remove_a(nullptr) && trt_GetLastError()==87 &&
          !remove_a(std::string(1024,'x').c_str()) && trt_GetLastError()==206,
          "directory removal rejects missing and overlong paths without truncation");
    auto oem=resolve_fn<int(TRT_GUEST_ABI*)(const char*,char*)>("user32.dll","OemToCharA");
    char buf[3]={'a',(char)130,0};
    check(oem && oem(buf,buf) && buf[0]=='a' && (u8)buf[1]==233 && !buf[2],"CP437 in-place conversion");
    auto palette=resolve_fn<void*(TRT_GUEST_ABI*)(void*)>("gdi32.dll","CreateHalftonePalette");
    auto entries=resolve_fn<u32(TRT_GUEST_ABI*)(void*,u32,u32,void*)>("gdi32.dll","GetPaletteEntries");
    void* pal=palette ? palette(dc) : nullptr;
    u8 rgb[4]={};
    check(pal && entries && entries(pal,11,1,rgb)==1 && rgb[0]==51 && !rgb[1] && !rgb[2],
          "first red step in halftone palette");
    auto region=resolve_fn<void*(TRT_GUEST_ABI*)(int,int,int,int)>("gdi32.dll","CreateRectRgn");
    auto select_clip=resolve_fn<int(TRT_GUEST_ABI*)(void*,void*)>("gdi32.dll","SelectClipRgn");
    auto clip=resolve_fn<int(TRT_GUEST_ABI*)(void*,void*)>("gdi32.dll","GetClipRgn");
    void* r=region ? region(1,1,5,5) : nullptr;
    check(r && clip && select_clip && clip(dc,r)==0 && select_clip(dc,r)==2 &&
          clip(dc,r)==1 && select_clip(dc,nullptr)==2 && clip(dc,r)==0,
          "explicit region distinguished from DC defaults");
    auto del=resolve_fn<int(TRT_GUEST_ABI*)(void*)>("gdi32.dll","DeleteObject");
    if (del) { del(r); del(pal); }
    auto tabs=resolve_fn<u32(TRT_GUEST_ABI*)(void*,const void*,int,int,const int*)>(
        "user32.dll","GetTabbedTextExtentW");
    int stop=60;
    check(tabs && (tabs(dc,u"a\tb",3,1,&stop)&65535)==60+(tabs(dc,u"b",1,0,nullptr)&65535),
          "custom tab stop uses current font width");
    auto focus = resolve_fn<int(TRT_GUEST_ABI*)(void*,i32*)>("user32.dll","DrawFocusRect");
    auto edge = resolve_fn<int(TRT_GUEST_ABI*)(void*,i32*,u32,u32)>("user32.dll","DrawEdge");
    auto pixel = resolve_fn<u32(TRT_GUEST_ABI*)(void*,int,int)>("gdi32.dll","GetPixel");
    auto fill = resolve_fn<u32(TRT_GUEST_ABI*)(void*,int,int,u32)>("gdi32.dll","SetPixel");
    i32 rect[] = {0,0,8,8};
    check(dc && focus && pixel && fill && fill(dc,0,0,0x123456)==0x123456 &&
          focus(dc,rect) && pixel(dc,0,0)==0xedcba9 && focus(dc,rect) && pixel(dc,0,0)==0x123456,
          "focus frame inverts and restores corner exactly once");
    check(edge && dc && pixel && edge(dc,rect,5,0x280f) && rect[0]==2 && rect[3]==6 &&
          pixel(dc,0,0)==0xffffff && pixel(dc,7,7)==0x404040 && pixel(dc,3,3)==0xc8d0d4 &&
          !edge(dc,rect,5,0x1f) && trt_GetLastError()==50,
          "raised edge draws both sides, fills middle, adjusts rectangle and rejects diagonal");
    using Draw = int(TRT_GUEST_ABI*)(void*,const void*,int,i32*,u32,u32*);
    auto ansi = resolve_fn<Draw>("user32.dll","DrawTextExA");
    auto wide = resolve_fn<Draw>("user32.dll","DrawTextExW");
    u32 params[] = {20,0,2,4,0};
    i32 r1[] = {0,0,80,20}, r2[] = {0,0,80,20};
    check(ansi && wide && wide(dc,u"abc",-1,r1,0x420,nullptr)>0 &&
          ansi(dc,"abc",-1,r2,0x420,params)==r1[3] && r2[2]==r1[2]+6 && params[4]==3,
          "DrawTextEx counts characters and includes both margins in measured width");
    params[0]=16;
    check(ansi && !ansi(dc,"abc",3,r2,0x420,params) && trt_GetLastError()==87,
          "bad DRAWTEXTPARAMS size rejected");
  }
  auto set_text = resolve_fn<u32(TRT_GUEST_ABI*)(void*, u32)>(
      "gdi32.dll", "SetTextColor");
  auto get_text = resolve_fn<u32(TRT_GUEST_ABI*)(void*)>(
      "gdi32.dll", "GetTextColor");
  auto set_bk = resolve_fn<u32(TRT_GUEST_ABI*)(void*, u32)>(
      "gdi32.dll", "SetBkColor");
  auto get_bk = resolve_fn<u32(TRT_GUEST_ABI*)(void*)>("gdi32.dll",
                                                       "GetBkColor");
  if (dc && set_text && get_text && set_bk && get_bk) {
    set_text(dc, 0x112233);
    set_bk(dc, 0x445566);
    check(get_text(dc) == 0x112233 && get_bk(dc) == 0x445566,
          "run113 GetTextColor/GetBkColor round-trip");
  } else {
    check(false, "run113 GetTextColor/GetBkColor round-trip");
  }
  auto set_rop = resolve_fn<int(TRT_GUEST_ABI*)(void*, int)>("gdi32.dll",
                                                              "SetROP2");
  auto get_rop = resolve_fn<int(TRT_GUEST_ABI*)(void*)>("gdi32.dll",
                                                        "GetROP2");
  check(dc && set_rop && get_rop && set_rop(dc, 7) == 13 &&
            get_rop(dc) == 7 && set_rop(dc, 99) == 0 && get_rop(dc) == 7,
        "run113 SetROP2/GetROP2");
  auto set_layout = resolve_fn<u32(TRT_GUEST_ABI*)(void*, u32)>(
      "gdi32.dll", "SetLayout");
  auto get_layout = resolve_fn<u32(TRT_GUEST_ABI*)(void*)>("gdi32.dll",
                                                           "GetLayout");
  check(dc && set_layout && get_layout && set_layout(dc, 1) == 0 &&
            get_layout(dc) == 1 && set_layout(dc, 0x40) == (u32)-1,
        "run113 SetLayout/GetLayout");

  // Map mode + extents + origins + transforms.
  auto set_mm = resolve_fn<int(TRT_GUEST_ABI*)(void*, int)>("gdi32.dll",
                                                            "SetMapMode");
  auto set_vp_ext = resolve_fn<int(TRT_GUEST_ABI*)(void*, int, int, void*)>(
      "gdi32.dll", "SetViewportExtEx");
  auto set_win_ext = resolve_fn<int(TRT_GUEST_ABI*)(void*, int, int, void*)>(
      "gdi32.dll", "SetWindowExtEx");
  auto get_vp_ext = resolve_fn<int(TRT_GUEST_ABI*)(void*, void*)>(
      "gdi32.dll", "GetViewportExtEx");
  auto scale_vp = resolve_fn<int(TRT_GUEST_ABI*)(void*, int, int, int, int,
                                                 void*)>(
      "gdi32.dll", "ScaleViewportExtEx");
  auto set_vp_org = resolve_fn<int(TRT_GUEST_ABI*)(void*, int, int, void*)>(
      "gdi32.dll", "SetViewportOrgEx");
  auto set_win_org = resolve_fn<int(TRT_GUEST_ABI*)(void*, int, int, void*)>(
      "gdi32.dll", "SetWindowOrgEx");
  auto off_vp = resolve_fn<int(TRT_GUEST_ABI*)(void*, int, int, void*)>(
      "gdi32.dll", "OffsetViewportOrgEx");
  auto off_win = resolve_fn<int(TRT_GUEST_ABI*)(void*, int, int, void*)>(
      "gdi32.dll", "OffsetWindowOrgEx");
  auto lp2dp = resolve_fn<int(TRT_GUEST_ABI*)(void*, void*, int)>(
      "gdi32.dll", "LPtoDP");
  auto dp2lp = resolve_fn<int(TRT_GUEST_ABI*)(void*, void*, int)>(
      "gdi32.dll", "DPtoLP");
  bool xform_ok = false;
  if (dc && set_mm && set_vp_ext && set_win_ext && get_vp_ext && scale_vp &&
      set_vp_org && set_win_org && off_vp && off_win && lp2dp && dp2lp) {
    i32 prev[2] = {-1, -1};
    xform_ok = set_vp_ext(dc, 5, 5, prev) == 0;  // MM_TEXT rejects extents
    set_mm(dc, 8);                               // MM_ANISOTROPIC
    xform_ok = xform_ok && set_win_ext(dc, 100, 100, prev) == 1 &&
               set_vp_ext(dc, 200, 50, prev) == 1;
    i32 ext[2] = {0, 0};
    xform_ok = xform_ok && get_vp_ext(dc, ext) == 1 && ext[0] == 200 &&
               ext[1] == 50;
    xform_ok = xform_ok && scale_vp(dc, 1, 2, 2, 1, prev) == 1 &&
               prev[0] == 200 && prev[1] == 50;
    // vp ext now 100x100, win ext 100x100: identity scale.
    set_win_ext(dc, 50, 200, prev);  // x scale 2, y scale 0.5
    set_vp_org(dc, 10, 20, prev);
    set_win_org(dc, 5, 5, prev);
    i32 pt[2] = {15, 25};
    // dev = (15-5)*2+10=30, (25-5)*0.5+20=30
    xform_ok = xform_ok && lp2dp(dc, pt, 1) == 1 && pt[0] == 30 &&
               pt[1] == 30;
    xform_ok = xform_ok && dp2lp(dc, pt, 1) == 1 && pt[0] == 15 &&
               pt[1] == 25;
    i32 org[2] = {0, 0};
    xform_ok = xform_ok && off_vp(dc, 1, 2, org) == 1 && org[0] == 10 &&
               org[1] == 20 && off_win(dc, -5, -5, org) == 1 &&
               org[0] == 5 && org[1] == 5;
    set_mm(dc, 1);
    set_vp_org(dc, 0, 0, prev);
    set_win_org(dc, 0, 0, prev);
  }
  check(xform_ok, "run113 GDI extents/origins/DPtoLP/LPtoDP");

  auto pt_vis = resolve_fn<int(TRT_GUEST_ABI*)(void*, int, int)>(
      "gdi32.dll", "PtVisible");
  auto rect_vis = resolve_fn<int(TRT_GUEST_ABI*)(void*, const void*)>(
      "gdi32.dll", "RectVisible");
  i32 far_rect[4] = {100000, 100000, 100100, 100100};
  check(dc && pt_vis && rect_vis && pt_vis(dc, 1, 1) == 1 &&
            pt_vis(dc, 100000, 100000) == 0 &&
            rect_vis(dc, far_rect) == 0,
        "run113 PtVisible/RectVisible");

  auto create_rgn = resolve_fn<void*(TRT_GUEST_ABI*)(int, int, int, int)>(
      "gdi32.dll", "CreateRectRgn");
  auto set_rgn = resolve_fn<int(TRT_GUEST_ABI*)(void*, int, int, int, int)>(
      "gdi32.dll", "SetRectRgn");
  auto get_rgn_box = resolve_fn<int(TRT_GUEST_ABI*)(void*, void*)>(
      "gdi32.dll", "GetRgnBox");
  void* rgn = create_rgn ? create_rgn(0, 0, 10, 10) : nullptr;
  i32 box[4] = {};
  check(rgn && set_rgn && set_rgn(rgn, 3, 4, 30, 40) == 1 && get_rgn_box &&
            get_rgn_box(rgn, box) != 0 && box[0] == 3 && box[2] == 30,
        "run113 SetRectRgn");

  auto hatch = resolve_fn<void*(TRT_GUEST_ABI*)(int, u32)>(
      "gdi32.dll", "CreateHatchBrush");
  auto get_obj = resolve_fn<int(TRT_GUEST_ABI*)(void*, int, void*)>(
      "gdi32.dll", "GetObjectW");
  auto obj_type = resolve_fn<u32(TRT_GUEST_ABI*)(void*)>("gdi32.dll",
                                                         "GetObjectType");
  void* hb = hatch ? hatch(2, 0x0000FF) : nullptr;
  u8 lb[24] = {};
  u32 lb_style = 99, lb_color = 0;
  u64 lb_hatch = 99;
  const int lb_n = (hb && get_obj) ? get_obj(hb, sizeof(lb), lb) : 0;
  memcpy(&lb_style, lb, 4);
  memcpy(&lb_color, lb + 4, 4);
  memcpy(&lb_hatch, lb + 8, 8);
  check(hb && lb_n == 16 && lb_style == 2 && lb_color == 0x0000FF &&
            lb_hatch == 2,
        "run113 CreateHatchBrush GetObjectW LOGBRUSH");
  check(obj_type && hb && obj_type(hb) == 2 && rgn && obj_type(rgn) == 8 &&
            dc && obj_type(dc) == 3 && obj_type(nullptr) == 0 &&
            obj_type((void*)(uintptr_t)0x8000001F) == 5,
        "run113 GetObjectType");

  auto create_dib = resolve_fn<void*(TRT_GUEST_ABI*)(void*, const void*, u32,
                                                      const void*, const void*,
                                                      u32)>(
      "gdi32.dll", "CreateDIBitmap");
  u8 bmih[40] = {};
  u32 hdr_size = 40;
  i32 bw = 2, bh = 2;
  u16 planes = 1, bpp = 32;
  memcpy(bmih, &hdr_size, 4);
  memcpy(bmih + 4, &bw, 4);
  memcpy(bmih + 8, &bh, 4);
  memcpy(bmih + 12, &planes, 2);
  memcpy(bmih + 14, &bpp, 2);
  u32 pixels[4] = {0x11111111, 0x22222222, 0x33333333, 0x44444444};
  void* dib = create_dib
                  ? create_dib(dc, bmih, 4 /*CBM_INIT*/, pixels, bmih, 0)
                  : nullptr;
  check(dib != nullptr && obj_type && obj_type(dib) == 7,
        "run113 CreateDIBitmap");
  check(create_dib && create_dib(dc, nullptr, 0, nullptr, nullptr, 0) ==
                          nullptr,
        "run113 CreateDIBitmap null header fails");

  auto sys_pal = resolve_fn<u32(TRT_GUEST_ABI*)(void*, u32, u32, void*)>(
      "gdi32.dll", "GetSystemPaletteEntries");
  u8 pal[256 * 4] = {};
  check(dc && sys_pal && sys_pal(dc, 0, 256, pal) == 256 && pal[0] == 0 &&
            pal[255 * 4] == 255 && pal[255 * 4 + 1] == 255 &&
            pal[255 * 4 + 2] == 255 && sys_pal(dc, 250, 256, pal) == 6,
        "run113 GetSystemPaletteEntries");
  auto nearest = resolve_fn<u32(TRT_GUEST_ABI*)(void*, u32)>(
      "gdi32.dll", "GetNearestPaletteIndex");
  check(nearest && nearest((void*)(uintptr_t)0x8000001F, 0xFFFFFF) == 225 &&
            nearest(nullptr, 0) == (u32)-1,
        "run113 GetNearestPaletteIndex");
  auto escape = resolve_fn<int(TRT_GUEST_ABI*)(void*, int, int, const void*,
                                                int, void*)>("gdi32.dll",
                                                             "Escape");
  check(dc && escape && escape(dc, 8 /*QUERYESCSUPPORT*/, 4, nullptr, 0,
                               nullptr) == 0,
        "run113 Escape QUERYESCSUPPORT unsupported");
  auto copy_meta = resolve_fn<void*(TRT_GUEST_ABI*)(void*, const char*)>(
      "gdi32.dll", "CopyMetaFileA");
  check(copy_meta && copy_meta(nullptr, nullptr) == nullptr,
        "run113 CopyMetaFileA invalid handle NULL");

  // kernel32 atoms / profile / volume / ANSI file twins.
  auto add_atom = resolve_fn<u32(TRT_STDCALL*)(const char*)>(
      "kernel32.dll", "GlobalAddAtomA");
  auto find_atom = resolve_fn<u32(TRT_STDCALL*)(const char*)>(
      "kernel32.dll", "GlobalFindAtomA");
  auto del_atom = resolve_fn<u32(TRT_STDCALL*)(u32)>("kernel32.dll",
                                                     "GlobalDeleteAtom");
  auto atom_name = resolve_fn<u32(TRT_STDCALL*)(u32, char*, int)>(
      "kernel32.dll", "GlobalGetAtomNameA");
  bool atom_ok = false;
  if (add_atom && find_atom && del_atom && atom_name) {
    const u32 a1 = add_atom("Run113TestAtom");
    const u32 a2 = add_atom("run113testatom");
    char name_buf[64] = {};
    atom_ok = a1 >= 0xC000 && a1 == a2 &&
              find_atom("RUN113TESTATOM") == a1 &&
              atom_name(a1, name_buf, sizeof(name_buf)) == 14 &&
              strcmp(name_buf, "Run113TestAtom") == 0 &&
              del_atom(a1) == 0 && find_atom("Run113TestAtom") == a1 &&
              del_atom(a1) == 0 && find_atom("Run113TestAtom") == 0 &&
              add_atom((const char*)(uintptr_t)0xC123) == 0xC123;
  }
  check(atom_ok, "run113 global atom table");
  auto g_handle = resolve_fn<void*(TRT_STDCALL*)(const void*)>(
      "kernel32.dll", "GlobalHandle");
  auto g_flags = resolve_fn<u32(TRT_STDCALL*)(void*)>("kernel32.dll",
                                                      "GlobalFlags");
  int anchor = 0;
  check(g_handle && g_flags && g_handle(&anchor) == &anchor &&
            g_flags(&anchor) == 0 && g_flags(nullptr) == 0x8000,
        "run113 GlobalHandle/GlobalFlags");
  auto prof_int = resolve_fn<u32(TRT_STDCALL*)(const char*, const char*, int)>(
      "kernel32.dll", "GetProfileIntA");
  check(prof_int && prof_int("run113", "missing", 42) == 42,
        "run113 GetProfileIntA default");
  auto vol_info = resolve_fn<int(TRT_STDCALL*)(const char*, char*, u32, u32*,
                                                u32*, u32*, char*, u32)>(
      "kernel32.dll", "GetVolumeInformationA");
  char vol[64] = {}, fs[32] = {};
  u32 serial = 0, max_comp = 0, fs_flags = 0;
  check(vol_info &&
            vol_info("C:\\", vol, sizeof(vol), &serial, &max_comp, &fs_flags,
                     fs, sizeof(fs)) == 1 &&
            strcmp(vol, "TIRAMISU") == 0 && strcmp(fs, "NTFS") == 0,
        "run113 GetVolumeInformationA");
  auto copy_file = resolve_fn<int(TRT_STDCALL*)(const char*, const char*, int)>(
      "kernel32.dll", "CopyFileA");
  auto file_attrs = resolve_fn<int(TRT_STDCALL*)(const char*, u32, void*)>(
      "kernel32.dll", "GetFileAttributesExA");
  u8 attr_info[64] = {};
  check(copy_file && copy_file("C:\\nope113.bin", "C:\\nope113b.bin", 0) == 0 &&
            file_attrs &&
            file_attrs("C:\\nope113.bin", 0, attr_info) == 0,
        "run113 CopyFileA/GetFileAttributesExA missing file fails");

  // user32 surface.
  auto char_upper = resolve_fn<u32(TRT_STDCALL*)(char*, u32)>(
      "user32.dll", "CharUpperBuffA");
  char upper_buf[] = "aBc9z";
  check(char_upper && char_upper(upper_buf, 5) == 5 &&
            strcmp(upper_buf, "ABC9Z") == 0,
        "run113 CharUpperBuffA");
  auto create_accel = resolve_fn<void*(TRT_STDCALL*)(void*, int)>(
      "user32.dll", "CreateAcceleratorTableA");
  auto copy_accel = resolve_fn<int(TRT_STDCALL*)(void*, void*, int)>(
      "user32.dll", "CopyAcceleratorTableA");
  u8 accel_in[12] = {1, 0, 0x41, 0, 0x64, 0, 3, 0, 0x42, 0, 0x65, 0};
  void* haccel = create_accel ? create_accel(accel_in, 2) : nullptr;
  u8 accel_out[12] = {};
  check(haccel && copy_accel && copy_accel(haccel, nullptr, 0) == 2 &&
            copy_accel(haccel, accel_out, 2) == 2 &&
            memcmp(accel_in, accel_out, 12) == 0,
        "run113 CopyAcceleratorTableA");
  check(resolve_fn<void*>("user32.dll", "CreateDialogIndirectParamA") &&
            resolve_fn<void*>("user32.dll", "DefFrameProcA") &&
            resolve_fn<void*>("user32.dll", "DefMDIChildProcA"),
        "run113 dialog/MDI defaults resolve");
  auto load_str_a = resolve_fn<int(TRT_STDCALL*)(void*, u32, char*, int)>(
      "user32.dll", "LoadStringA");
  char str_buf[64] = {};
  check(load_str_a && load_str_a(nullptr, 99999, str_buf, sizeof(str_buf)) == 0 &&
            resolve_fn<void*>("user32.dll", "LoadStringW") != nullptr,
        "run113 LoadStringA/W on user32");

  // shell / shlwapi / registry.
  auto browse = resolve_fn<void*(TRT_GUEST_ABI*)(const void*)>(
      "shell32.dll", "SHBrowseForFolderA");
  check(browse && browse(nullptr) == nullptr,
        "run113 SHBrowseForFolderA cancelled (no picker)");
  auto path_ext = resolve_fn<char*(TRT_GUEST_ABI*)(const char*)>(
      "shlwapi.dll", "PathFindExtensionA");
  check(path_ext && strcmp(path_ext("C:\\a\\file.tar.gz"), ".gz") == 0 &&
            strcmp(path_ext("C:\\a\\file"), "") == 0,
        "run113 PathFindExtensionA last dot");
  auto strip_root = resolve_fn<int(TRT_GUEST_ABI*)(char*)>(
      "shlwapi.dll", "PathStripToRootA");
  char drive_path[] = "C:\\foo\\bar.txt";
  char unc_path[] = "\\\\server\\share\\foo";
  char rel_path[] = "foo\\bar";
  check(strip_root && strip_root(drive_path) == 1 &&
            strcmp(drive_path, "C:\\") == 0 && strip_root(unc_path) == 1 &&
            strcmp(unc_path, "\\\\server\\share\\") == 0 &&
            strip_root(rel_path) == 0 && strcmp(rel_path, "foo\\bar") == 0,
        "run113 PathStripToRootA");
  auto reg_query = resolve_fn<int(TRT_GUEST_ABI*)(u64, const char*, char*,
                                                  i32*)>(
      "advapi32.dll", "RegQueryValueA");
  i32 reg_len = 0;
  check(reg_query &&
            reg_query(0x80000002ULL, "Software\\Run113Missing", nullptr,
                      &reg_len) != 0,
        "run113 RegQueryValueA missing subkey errors");

  // oleaut32 DATE + LoadTypeLib + IFont.
  struct st_t { u16 year, month, dow, day, hour, minute, second, ms; };
  auto st2vt = resolve_fn<int(TRT_GUEST_ABI*)(const void*, double*)>(
      "oleaut32.dll", "SystemTimeToVariantTime");
  auto vt2st = resolve_fn<int(TRT_GUEST_ABI*)(double, void*)>(
      "oleaut32.dll", "VariantTimeToSystemTime");
  st_t st{2026, 12, 0, 12, 18, 30, 15, 0};
  double vt = 0;
  st_t back{};
  check(st2vt && vt2st && st2vt(&st, &vt) == 1 && vt > 46300 &&
            vt2st(vt, &back) == 1 && back.year == 2026 && back.month == 12 &&
            back.day == 12 && back.hour == 18 && back.minute == 30 &&
            back.dow == 6 /*Saturday*/,
        "run113 SystemTimeToVariantTime round-trip");
  auto var_bstr = resolve_fn<int(TRT_GUEST_ABI*)(double, u32, u32, void**)>(
      "oleaut32.dll", "VarBstrFromDate");
  void* bstr = nullptr;
  const int vb_rc = var_bstr ? var_bstr(vt, 0, 1 /*DATEVALUEONLY*/, &bstr) : -1;
  check(vb_rc == 0 && bstr && ((u16*)bstr)[0] == '1' &&
            ((u16*)bstr)[1] == '2',
        "run113 VarBstrFromDate date only");
  auto load_tl = resolve_fn<int(TRT_GUEST_ABI*)(const u16*, void**)>(
      "oleaut32.dll", "LoadTypeLib");
  void* tl = (void*)(uintptr_t)0xdead;
  check(load_tl && load_tl(nullptr, &tl) == (int)0x80029C4A &&
            tl == nullptr,
        "run113 LoadTypeLib TYPE_E_CANTLOADLIBRARY");
  check(resolve_fn<void*>("oleaut32.dll", "#114") &&
            resolve_fn<void*>("oleaut32.dll", "#161") &&
            resolve_fn<void*>("oleaut32.dll", "#184") &&
            resolve_fn<void*>("oleaut32.dll", "#185") &&
            resolve_fn<void*>("oleaut32.dll", "#420"),
        "run113 oleaut32 ordinals resolve");
  auto create_font = resolve_fn<int(TRT_GUEST_ABI*)(const void*, const void*,
                                                     void**)>(
      "oleaut32.dll", "OleCreateFontIndirect");
  static const u8 iid_ifont[16] = {0x86, 0xB2, 0x96, 0xB1, 0xB4, 0xBA, 0x1A,
                                   0x10, 0xB6, 0x9C, 0x00, 0xAA, 0x00, 0x34,
                                   0x1D, 0x07};
  u8 font_desc[40] = {};
  const u16 font_name[] = {'T', 'a', 'h', 'o', 'm', 'a', 0};
  const u32 fd_cb = sizeof(font_desc);
  memcpy(font_desc, &fd_cb, 4);
  const u16* name_ptr = font_name;
  memcpy(font_desc + 8, &name_ptr, 8);
  const i64 cy = 14 * 10000;
  memcpy(font_desc + 16, &cy, 8);
  const i16 weight = 700, charset = 0, italic = -1;
  memcpy(font_desc + 24, &weight, 2);
  memcpy(font_desc + 26, &charset, 2);
  memcpy(font_desc + 28, &italic, 2);
  void* font = nullptr;
  bool font_ok = create_font &&
                 create_font(font_desc, iid_ifont, &font) == 0 && font;
  if (font_ok) {
    void** vt2 = *(void***)font;
    using get_name_fn = int(TRT_GUEST_ABI*)(void*, void**);
    using get_size_fn = int(TRT_GUEST_ABI*)(void*, i64*);
    using get_bold_fn = int(TRT_GUEST_ABI*)(void*, i16*);
    using get_hfont_fn = int(TRT_GUEST_ABI*)(void*, void**);
    using clone_fn = int(TRT_GUEST_ABI*)(void*, void**);
    using release_fn = u32(TRT_GUEST_ABI*)(void*);
    void* name_bstr = nullptr;
    i64 got_cy = 0;
    i16 bold = 0;
    void* hfont = nullptr;
    void* clone = nullptr;
    font_ok = ((get_name_fn)vt2[8])(font, &name_bstr) == 0 && name_bstr &&
              ((u16*)name_bstr)[0] == 'T' &&
              ((get_size_fn)vt2[10])(font, &got_cy) == 0 && got_cy == cy &&
              ((get_bold_fn)vt2[12])(font, &bold) == 0 && bold == -1 &&
              ((get_hfont_fn)vt2[24])(font, &hfont) == 0 && hfont &&
              ((clone_fn)vt2[25])(font, &clone) == 0 && clone;
    if (clone) ((release_fn)(*(void***)clone)[2])(clone);
    ((release_fn)vt2[2])(font);
  }
  check(font_ok, "run113 OleCreateFontIndirect IFont");

  // x86 arity answers for the new surface (slots, doubles count twice).
  check(trt_abi_arg_count("gdi32.dll", "DPtoLP") == 3 &&
            trt_abi_arg_count("kernel32.dll", "GlobalAddAtomA") == 1 &&
            trt_abi_arg_count("user32.dll", "LoadStringA") == 4 &&
            trt_abi_arg_count("oleaut32.dll", "VarBstrFromDate") == 5 &&
            trt_abi_arg_count("oleaut32.dll", "#185") == 3 &&
            trt_abi_arg_count("oleaut32.dll", "OleCreateFontIndirect") == 3,
        "run113 x86 arity answers");
}



// NULLSLEEP.0.01: api-ms-win-security-base-l1-1-0 imports must reach the
// advapi32 token/SID implementations (contract family was unmapped).

static void test_halflife_pe32_guest_string_mem_and_paths() {
  x86_context ctx = {};
  x86_cpu_init(&ctx);
  const u32 stack_top = 0x00200000u;
  const u32 buf_a = 0x00300000u;
  const u32 buf_b = 0x00310000u;
  const u32 buf_w = 0x00320000u;
  const u32 unmapped = 0x00500000u;  // intentionally uncommitted
  x86_mem_commit(&ctx, stack_top - 0x1000u, 0x1000u);
  x86_mem_commit(&ctx, buf_a, 0x2000u);
  x86_mem_commit(&ctx, buf_b, 0x2000u);
  x86_mem_commit(&ctx, buf_w, 0x2000u);
  // xg_ensure_reserved marks all 4 GB mapped by default; explicitly unmap the probe page.
  const u32 unmapped_page = unmapped >> X86_PAGE_SHIFT;
  ctx.mem.map[unmapped_page >> 6] &= ~(1ull << (unmapped_page & 63));

  int nargs = 0, is_cdecl = 0;
  auto call = [&](const char* mod, const char* sym, u32 a0 = 0, u32 a1 = 0, u32 a2 = 0) -> u32 {
    ctx.running = 1;
    ctx.execution = X86_EXEC_OK;
    ctx.last_error = 0;
    ctx.regs.esp = stack_top - 0x40u;
    x86_mem_write32(&ctx, ctx.regs.esp, 0x00401000u);
    x86_mem_write32(&ctx, ctx.regs.esp + 4u, a0);
    x86_mem_write32(&ctx, ctx.regs.esp + 8u, a1);
    x86_mem_write32(&ctx, ctx.regs.esp + 12u, a2);
    nargs = -1;
    is_cdecl = -1;
    return x86_dispatch_import(&ctx, -1, mod, sym, &nargs, &is_cdecl);
  };

  // 1. kernel32!GetLongPathNameA / GetShortPathNameA (hl.exe os-fallback -> host strlen)
  memcpy(ctx.mem.base + buf_a, "C:\\valve\\hl.exe", 16);
  memset(ctx.mem.base + buf_b, 0, 64);
  check(call("kernel32.dll", "GetLongPathNameA", buf_a, 0, 0) == 16 && nargs == 3 && !is_cdecl,
        "PE32 GetLongPathNameA queries required length in guest memory");
  check(call("kernel32.dll", "GetLongPathNameA", buf_a, buf_b, 64) == 15 &&
            memcmp(ctx.mem.base + buf_b, "C:\\valve\\hl.exe", 16) == 0,
        "PE32 GetLongPathNameA copies path into guest buffer");
  check(call("kernel32.dll", "GetLongPathNameA", unmapped, buf_b, 64) == 0 &&
            ctx.last_error == 87 && ctx.running,
        "PE32 GetLongPathNameA rejects unmapped source without host fault");
  check(call("kernel32.dll", "GetShortPathNameA", buf_a, unmapped, 64) == 0 &&
            ctx.last_error == 87 && ctx.running,
        "PE32 GetShortPathNameA rejects unmapped destination without host fault");

  // 2. kernel32!lstrlenA/W, lstrcatA/W, lstrcpyW, lstrcpynA/W return guest VAs and guard unmapped pointers
  check(call("kernel32.dll", "lstrlenA", buf_a) == 15 && nargs == 1 && !is_cdecl,
        "PE32 lstrlenA measures guest ANSI string");
  check(call("kernel32.dll", "lstrlenA", unmapped) == 0 && ctx.running,
        "PE32 lstrlenA returns 0 on unmapped guest VA without host fault");
  memcpy(ctx.mem.base + buf_b, "valve", 6);
  memcpy(ctx.mem.base + buf_a, "\\hl.exe", 8);
  u32 cat_va = call("kernel32.dll", "lstrcatA", buf_b, buf_a);
  check(cat_va == buf_b && nargs == 2 && !is_cdecl &&
            call("kernel32.dll", "lstrlenA", cat_va) == 12 &&
            memcmp(ctx.mem.base + buf_b, "valve\\hl.exe", 13) == 0,
        "PE32 lstrcatA returns guest VA that chains cleanly into lstrlenA");
  check(call("kernel32.dll", "lstrcatA", unmapped, buf_a) == 0 && ctx.running,
        "PE32 lstrcatA rejects unmapped destination without host fault");
  u32 cpyn_va = call("kernel32.dll", "lstrcpynA", buf_b, buf_a, 5);
  check(cpyn_va == buf_b && nargs == 3 && !is_cdecl &&
            memcmp(ctx.mem.base + buf_b, "\\hl.", 5) == 0,
        "PE32 lstrcpynA copies bounded string and returns guest VA");

  const u16 wide_src[] = {'h','l','.','e','x','e',0};
  const u16 wide_pfx[] = {'c',':','\\',0};
  memcpy(ctx.mem.base + buf_w, wide_pfx, sizeof(wide_pfx));
  memcpy(ctx.mem.base + buf_w + 64u, wide_src, sizeof(wide_src));
  check(call("kernel32.dll", "lstrcatW", buf_w, buf_w + 64u) == buf_w &&
            call("kernel32.dll", "lstrlenW", buf_w) == 9,
        "PE32 lstrcatW returns guest VA and chains into lstrlenW");
  check(call("kernel32.dll", "lstrlenW", unmapped) == 0 && ctx.running,
        "PE32 lstrlenW returns 0 on unmapped guest VA without host fault");
  check(call("kernel32.dll", "GetLongPathNameW", buf_w, buf_w + 128u, 32) == 9 &&
            call("kernel32.dll", "lstrlenW", buf_w + 128u) == 9,
        "PE32 GetLongPathNameW copies wide path in guest memory");

  // 3. CRT pointer-returning string & memory functions return 32-bit guest VAs (not truncated 64-bit host ptrs)
  memcpy(ctx.mem.base + buf_a, "C:/Games/Half-Life/hl.exe", 26);
  u32 slash = call("msvcrt.dll", "strrchr", buf_a, (u32)'/');
  check(slash == buf_a + 18u && is_cdecl &&
            call("msvcrt.dll", "strlen", slash + 1u) == 6,
        "PE32 msvcrt!strrchr returns guest VA that chains into strlen");
  u32 sub = call("api-ms-win-crt-string-l1-1-0.dll", "strstr", buf_a, buf_a + 19u);
  check(sub == buf_a + 19u && is_cdecl,
        "PE32 api-ms-win-crt-string!strstr returns guest VA");
  u32 dup = call("ucrtbase.dll", "_strdup", buf_a);
  check(dup != 0 && dup != buf_a && call("ucrtbase.dll", "strlen", dup) == 25,
        "PE32 ucrtbase!_strdup allocates in guest arena and chains into strlen");
  u32 mc = call("vcruntime140.dll", "memcpy", buf_b, buf_a, 26);
  check(mc == buf_b && is_cdecl && call("msvcrt.dll", "strlen", mc) == 25,
        "PE32 vcruntime140!memcpy returns guest VA");
  u32 ms = call("msvcrt.dll", "memset", buf_b, (u32)'A', 5);
  ctx.mem.base[buf_b + 5u] = 0;
  check(ms == buf_b && call("msvcrt.dll", "strlen", ms) == 5,
        "PE32 msvcrt!memset returns guest VA");
  u32 mh = call("msvcrt.dll", "memchr", buf_a, (u32)'H', 26);
  check(mh == buf_a + 9u, "PE32 msvcrt!memchr returns guest VA");
  u32 ncp = call("msvcrt.dll", "strncpy", buf_b, buf_a, 8);
  ctx.mem.base[buf_b + 8u] = 0;
  check(ncp == buf_b && memcmp(ctx.mem.base + buf_b, "C:/Games", 9) == 0,
        "PE32 msvcrt!strncpy returns guest VA");
  check(call("msvcrt.dll", "strlen", unmapped) == 0 && !ctx.running &&
            ctx.execution == X86_EXEC_GUEST_ERROR,
        "PE32 msvcrt!strlen raises guest error on unmapped VA instead of host faulting");
  check(call("msvcrt.dll", "memcpy", unmapped, buf_a, 8) == 0 && !ctx.running &&
            ctx.execution == X86_EXEC_GUEST_ERROR,
        "PE32 msvcrt!memcpy raises guest error on unmapped dest instead of host faulting");

  // 4. WriteConsoleOutputAttribute bridged (hltv.exe os-fallback)
  void* wcoa = trt_resolve_export("kernel32.dll", "WriteConsoleOutputAttribute", 0);
  check(wcoa != nullptr && wcoa != (void*)&trt_stub_thunk,
        "kernel32!WriteConsoleOutputAttribute is bridged (no os fallback)");

  // 5. PE32 IsBad*Ptr validates against guest page table (never host VirtualQuery / AV)
  check(call("kernel32.dll", "IsBadReadPtr", buf_a, 16) == 0 && nargs == 2 && !is_cdecl,
        "PE32 IsBadReadPtr accepts mapped guest range");
  check(call("kernel32.dll", "IsBadReadPtr", unmapped, 16) == 1 && ctx.running,
        "PE32 IsBadReadPtr rejects unmapped guest VA without host fault");
  check(call("kernel32.dll", "IsBadReadPtr", 0, 0) == 0 &&
            call("kernel32.dll", "IsBadReadPtr", 0, 4) == 1,
        "PE32 IsBadReadPtr handles NULL/zero-length per Win32 spec");
  check(call("kernel32.dll", "IsBadWritePtr", buf_b, 16) == 0 &&
            call("kernel32.dll", "IsBadWritePtr", unmapped, 16) == 1,
        "PE32 IsBadWritePtr validates mapped vs unmapped guest range");
  check(call("kernel32.dll", "IsBadCodePtr", buf_a) == 0 &&
            call("kernel32.dll", "IsBadCodePtr", unmapped) == 1 &&
            call("kernel32.dll", "IsBadCodePtr", 0) == 1,
        "PE32 IsBadCodePtr validates mapped vs unmapped guest VA");
  check(call("kernel32.dll", "IsBadStringPtrA", buf_a, 64) == 0 &&
            call("kernel32.dll", "IsBadStringPtrA", unmapped, 64) == 1,
        "PE32 IsBadStringPtrA validates mapped vs unmapped guest ANSI string");
  check(call("kernel32.dll", "IsBadStringPtrW", buf_w, 32) == 0 &&
            call("kernel32.dll", "IsBadStringPtrW", unmapped, 32) == 1,
        "PE32 IsBadStringPtrW validates mapped vs unmapped guest wide string");

  // 6. PE32 CRT + kernel32 string comparisons guard unmapped guest pointers
  memcpy(ctx.mem.base + buf_a, "HalfLife", 9);
  memcpy(ctx.mem.base + buf_b, "halflife", 9);
  check(call("msvcrt.dll", "strcmp", buf_a, buf_a) == 0 &&
            (int)call("msvcrt.dll", "strcmp", buf_a, buf_b) < 0 &&
            call("ucrtbase.dll", "_stricmp", buf_a, buf_b) == 0 &&
            call("msvcrt.dll", "strncmp", buf_a, buf_a, 4) == 0 &&
            call("msvcrt.dll", "_strnicmp", buf_a, buf_b, 4) == 0,
        "PE32 CRT ANSI string comparisons work in guest memory");
  check(call("kernel32.dll", "lstrcmpA", buf_a, buf_a) == 0 &&
            call("kernel32.dll", "lstrcmpiA", buf_a, buf_b) == 0 &&
            call("kernel32.dll", "lstrcmpA", unmapped, buf_a) == 0 && ctx.running,
        "PE32 kernel32!lstrcmpA/lstrcmpiA compare safely and guard unmapped VAs");
  check(call("msvcrt.dll", "strcmp", unmapped, buf_a) == 0 && !ctx.running &&
            ctx.execution == X86_EXEC_GUEST_ERROR,
        "PE32 msvcrt!strcmp raises guest error on unmapped VA instead of host faulting");
  check(call("msvcrt.dll", "strncmp", buf_a, unmapped, 4) == 0 && !ctx.running &&
            ctx.execution == X86_EXEC_GUEST_ERROR,
        "PE32 msvcrt!strncmp raises guest error on unmapped VA instead of host faulting");
  const u16 wide_u[] = {'H','L',0};
  const u16 wide_l[] = {'h','l',0};
  memcpy(ctx.mem.base + buf_w, wide_u, sizeof(wide_u));
  memcpy(ctx.mem.base + buf_w + 64u, wide_l, sizeof(wide_l));
  check(call("msvcrt.dll", "wcscmp", buf_w, buf_w) == 0 &&
            call("msvcrt.dll", "_wcsicmp", buf_w, buf_w + 64u) == 0 &&
            call("msvcrt.dll", "wcsncmp", buf_w, buf_w, 2) == 0 &&
            call("kernel32.dll", "lstrcmpiW", buf_w, buf_w + 64u) == 0,
        "PE32 wide string comparisons work in guest memory");
  check(call("msvcrt.dll", "wcscmp", unmapped, buf_w) == 0 && !ctx.running &&
            ctx.execution == X86_EXEC_GUEST_ERROR,
        "PE32 msvcrt!wcscmp raises guest error on unmapped VA instead of host faulting");

  // 7. Guest 0xC0000005 containment: delivered to guest SEH handler when installed,
  //    cleanly halts as X86_EXEC_GUEST_ERROR when unhandled (never host-faults)
  const u32 teb_va = 0x00180000u;
  const u32 sentinel_va = 0x00190000u;
  const u32 handler_va = 0x00410000u;
  const u32 marker_va = buf_a + 0x100u;
  const u32 reg_va = stack_top - 0x20u;
  x86_mem_commit(&ctx, stack_top - 0x4000u, 0x4000u);
  x86_mem_commit(&ctx, teb_va, 0x1000u);
  x86_mem_commit(&ctx, sentinel_va, 0x1000u);
  x86_mem_commit(&ctx, handler_va, 0x1000u);
  ctx.mem.base[sentinel_va] = 0xF4u;                // HLT sentinel
  ctx.seh_sentinel = sentinel_va;
  // Guest SEH handler: mov eax, [esp+4]; mov eax, [eax]; mov [marker_va], eax; xor eax, eax; ret
  const u8 handler_code[] = {
      0x8Bu, 0x44u, 0x24u, 0x04u,                   // mov eax, [esp+4] (EXCEPTION_RECORD*)
      0x8Bu, 0x00u,                                 // mov eax, [eax]   (ExceptionCode)
      0xA3u, (u8)(marker_va & 0xFFu), (u8)((marker_va >> 8) & 0xFFu),
      (u8)((marker_va >> 16) & 0xFFu), (u8)((marker_va >> 24) & 0xFFu),
      0x31u, 0xC0u,                                 // xor eax, eax     (ExceptionContinueExecution)
      0xC3u,                                        // ret
  };
  memcpy(ctx.mem.base + handler_va, handler_code, sizeof(handler_code));
  x86_mem_write32(&ctx, marker_va, 0u);
  ctx.regs.fs_base = teb_va;
  x86_mem_write32(&ctx, reg_va, 0xFFFFFFFFu);       // Next = end of SEH chain
  x86_mem_write32(&ctx, reg_va + 4u, handler_va);   // Handler = guest SEH handler
  x86_mem_write32(&ctx, teb_va, reg_va);            // fs:[0] -> registration node
  ctx.regs.eip = 0x00401000u;
  call("msvcrt.dll", "strlen", unmapped);
  check(ctx.running == 1 && ctx.execution == X86_EXEC_OK &&
            x86_mem_read32(&ctx, marker_va) == 0xC0000005u,
        "PE32 guest 0xC0000005 in bridge dispatches to guest SEH handler cleanly");
  x86_mem_write32(&ctx, teb_va, 0xFFFFFFFFu);       // Uninstall guest SEH handler
  call("msvcrt.dll", "strlen", unmapped);
  check(!ctx.running && ctx.execution == X86_EXEC_GUEST_ERROR,
        "PE32 unhandled guest 0xC0000005 halts cleanly as X86_EXEC_GUEST_ERROR");

  x86_mem_free(&ctx);
}

static void test_security_base_nullsleep() {
  const char* contract = "api-ms-win-security-base-l1-1-0.dll";
  auto p_open = resolve_fn<int (TRT_GUEST_ABI*)(void*, u32, void**)>(
      contract, "OpenProcessToken");
  auto p_info = resolve_fn<int (TRT_GUEST_ABI*)(void*, u32, void*, u32, u32*)>(
      contract, "GetTokenInformation");
  auto p_adjust = resolve_fn<int (TRT_GUEST_ABI*)(void*, int, const void*, u32, void*, u32*)>(
      contract, "AdjustTokenPrivileges");
  auto p_sub = resolve_fn<u32* (TRT_GUEST_ABI*)(void*, u32)>(contract, "GetSidSubAuthority");
  auto p_subcount = resolve_fn<u8* (TRT_GUEST_ABI*)(void*)>(
      contract, "GetSidSubAuthorityCount");
  auto p_lookup = resolve_fn<int (TRT_GUEST_ABI*)(const char*, const char*, u64*)>(
      contract, "LookupPrivilegeValueA");
  check(p_open && p_info && p_adjust && p_sub && p_subcount && p_lookup,
        "security-base contract resolves token/SID surface");
  if (!(p_open && p_info && p_adjust && p_sub && p_subcount && p_lookup))
    return;
  void* token = nullptr;
  check(p_open(nullptr, 0x0008 | 0x0020, &token) == 1 && token,
        "security-base OpenProcessToken");
  // TokenUser (1): SID_AND_ATTRIBUTES + SID; walk it with the SID helpers.
  alignas(8) u8 buf[40] = {};
  memset(buf + 36, 0x5a, 4);
  u32 need = 0;
  check(!p_info(token, 1, buf, 35, &need) && need == 36 && trt_GetLastError() == 122,
        "short TokenUser reports required length");
  check(p_info(token, 1, buf, 36, &need) == 1 && need == 36 && buf[36] == 0x5a && buf[39] == 0x5a,
        "security-base GetTokenInformation TokenUser");
  void* sid = nullptr;
  memcpy(&sid, buf, sizeof(sid));
  check(sid && p_subcount(sid) && *p_subcount(sid) == 3,
        "GetSidSubAuthorityCount == 3");
  check(sid && p_sub(sid, 2) && *p_sub(sid, 2) == 1001,
        "GetSidSubAuthority RID == 1001");
  check(sid && p_sub(sid, 3) == nullptr,
        "GetSidSubAuthority out of range -> NULL");
  // Privileges: SeChangeNotify (23) held; SeDebug (20) not held.
  u64 luid = 0;
  check(p_lookup(nullptr, "SeDebugPrivilege", &luid) == 1 && luid == 20,
        "LookupPrivilegeValueA SeDebugPrivilege LUID 20");
  check(p_lookup(nullptr, "SeNoSuchPrivilege", &luid) == 0,
        "LookupPrivilegeValueA unknown -> FALSE");
  struct { u32 count, luid, high, attrs; } tp{1, 23, 0, 0};
  u8 prev[256] = {};
  u32 ret_len = 0;
  check(!p_adjust(token, 0, &tp, 15, prev, &ret_len) && ret_len == 16 &&
            trt_GetLastError() == 122, "short privilege output is atomic");
  check(p_adjust(token, 0, &tp, sizeof(prev), prev, &ret_len) == 1 &&
            ret_len == 16 && prev[0] == 1 && prev[4] == 23 && prev[12] == 3 && trt_GetLastError() == 0,
        "AdjustTokenPrivileges held privilege + previous state");
  tp.luid = 20;
  tp.attrs = 2;
  check(p_adjust(token, 0, &tp, 0, nullptr, &ret_len) == 1 && trt_GetLastError() == 1300,
        "AdjustTokenPrivileges unheld privilege returns TRUE "
        "(ERROR_NOT_ALL_ASSIGNED semantics)");
  check(p_adjust((void*)(uintptr_t)0x1234, 0, &tp, 0, nullptr, nullptr) == 0,
        "AdjustTokenPrivileges bad token -> FALSE");
}


static void test_queued35_patterns() {
  // 1. ApiSet downlevel rules (Wallpaper Engine)
  {
    check(resolve_fn<void*>("api-ms-win-downlevel-shell32-l1-1-0.dll", "SHGetFolderPathW") != nullptr,
          "apiset downlevel-shell32 -> shell32.dll");
    check(resolve_fn<void*>("api-ms-win-downlevel-advapi32-l1-1-0.dll", "RegOpenKeyExW") != nullptr,
          "apiset downlevel-advapi32 -> advapi32.dll");
    check(resolve_fn<void*>("api-ms-win-downlevel-user32-l1-1-0.dll", "GetWindowModuleFileNameW") != nullptr,
          "apiset downlevel-user32 -> user32.dll");
  }

  // 2. sys_extras: atlthunk, urlmon, sfc, wevtapi, winusb, windowscodecs
  {
    using AllocFn = void* (TRT_GUEST_ABI*)();
    using Hr3Fn = i32 (TRT_GUEST_ABI*)(void*, void**, u32);
    using WinUsbInitFn = int (TRT_GUEST_ABI*)(void*, void**);
    using EvtCloseFn = int (TRT_GUEST_ABI*)(void*);
    auto atl = resolve_fn<AllocFn>("atlthunk.dll", "AtlThunk_AllocateData");
    auto url = resolve_fn<Hr3Fn>("urlmon.dll", "CoInternetCreateSecurityManager");
    auto wusb = resolve_fn<WinUsbInitFn>("winusb.dll", "WinUsb_Initialize");
    auto evtc = resolve_fn<EvtCloseFn>("wevtapi.dll", "EvtClose");
    auto wic = resolve_fn<void*>("windowscodecs.dll", "WICConvertBitmapSource");
    auto sfc = resolve_fn<void*>("sfc.dll", "SRSetRestorePointW");
    void* out = (void*)0x1;
    check(atl && atl() == nullptr, "atlthunk AtlThunk_AllocateData returns NULL (honest fallback)");
    check(url && url(nullptr, &out, 0) == 0 && out != nullptr,
          "urlmon CoInternetCreateSecurityManager real object (R7)");
    if (out && out != (void*)0x1) {
      void** vtbl = *(void***)out;
      ((u32(TRT_GUEST_ABI*)(void*))vtbl[2])(out);  // Release
    }
    out = (void*)0x1;
    check(wusb && wusb(nullptr, &out) == 0 && out == nullptr, "winusb WinUsb_Initialize honest FALSE");
    check(evtc && evtc(nullptr) == 1 && wic && sfc, "wevtapi/windowscodecs/sfc exports resolve");
  }

  // 3. cfgmgr32 / setupapi (Nebula, UploadedGame, NULLSLEEP)
  {
    using LocateW = i32 (TRT_GUEST_ABI*)(u32*, const u16*, u32);
    using ListSzW = i32 (TRT_GUEST_ABI*)(u32*, const void*, const u16*, u32);
    using ListW = i32 (TRT_GUEST_ABI*)(const void*, const u16*, u16*, u32, u32);
    auto loc = resolve_fn<LocateW>("cfgmgr32.dll", "CM_Locate_DevNodeW");
    auto lsz = resolve_fn<ListSzW>("setupapi.dll", "CM_Get_Device_Interface_List_SizeW");
    auto lst = resolve_fn<ListW>("setupapi.dll", "CM_Get_Device_Interface_ListW");
    u32 dev = 0, len = 0;
    const u16 id[] = {'H','T','R','E','E','\\','R','O','O','T','\\','0',0};
    const u16 bogus[] = {'R','O','O','T',0};
    u16 buf[4] = {1, 1, 1, 1};
    check(loc && loc(&dev, id, 0) == 0 && dev != 0, "cfgmgr32 CM_Locate_DevNodeW locates the root devnode");
    check(loc && loc(&dev, bogus, 0) == 0x0D, "R10 CM_Locate_DevNodeW refuses an absent device");
    check(lsz && lsz(&len, nullptr, nullptr, 0) == 0x03, "R10 CM_Get_Device_Interface_List_SizeW null GUID = CR_INVALID_POINTER");
    check(lst && lst(nullptr, nullptr, buf, 4, 0) == 0x03, "R10 CM_Get_Device_Interface_ListW null GUID = CR_INVALID_POINTER");
  }

  // 4. user32_gap (Nebula, Drunken Wrestlers 2)
  {
    using InputSrcFn = int (TRT_GUEST_ABI*)(void*);
    using DispCfgFn = i32 (TRT_GUEST_ABI*)(const void*);
    auto isrc = resolve_fn<InputSrcFn>("user32.dll", "GetCurrentInputMessageSource");
    auto dcfg = resolve_fn<DispCfgFn>("user32.dll", "DisplayConfigSetDeviceInfo");
    auto wmfn = resolve_fn<void*>("user32.dll", "GetWindowModuleFileNameW");
    u32 fields[2] = {99, 99};
    check(isrc && isrc(fields) == 1 && fields[0] == 0 && fields[1] == 0, "user32 GetCurrentInputMessageSource");
    check(dcfg && dcfg(nullptr) == 50 && wmfn, "user32 DisplayConfigSetDeviceInfo + GetWindowModuleFileNameW");
  }

  // 5. kernel32 / psapi / dbghelp / mf / nvapi / d3dx11 / steam
  {
    using PrefetchFn = int (TRT_GUEST_ABI*)(void*, size_t, const void*, u32);
    using SpinFn = u32 (TRT_GUEST_ABI*)(void*, u32);
    using CurrFn = int (TRT_GUEST_ABI*)(u32, u32, const u16*, const void*, u16*, int);
    using Wow64Fn = u32 (TRT_GUEST_ABI*)(u16*, u32);
    using EnumProcFn = int (TRT_GUEST_ABI*)(u32*, u32, u32*);
    using MfEnumFn = i32 (TRT_GUEST_ABI*)(void*, void***, u32*);
    auto pref = resolve_fn<PrefetchFn>("kernel32.dll", "PrefetchVirtualMemory");
    auto spin = resolve_fn<SpinFn>("kernel32.dll", "SetCriticalSectionSpinCount");
    auto curr = resolve_fn<CurrFn>("kernel32.dll", "GetCurrencyFormatW");
    auto wow64 = resolve_fn<Wow64Fn>("kernel32.dll", "GetSystemWow64DirectoryW");
    auto ep = resolve_fn<EnumProcFn>("kernel32.dll", "K32EnumProcesses");
    auto mfe = resolve_fn<MfEnumFn>("mf.dll", "MFEnumDeviceSources");
    u8 cs_buf[48] = {};
    u16 in_val[] = {'1','2','.','5','0',0};
    u16 out_w[32] = {};
    u32 pids[4] = {}, ret_cb = 0;
    void** mf_out = (void**)0x1;
    u32 mf_cnt = 99;
    check(pref && pref(nullptr, 0, nullptr, 0) == 1, "kernel32 PrefetchVirtualMemory");
    check(spin && spin(cs_buf, 4000) == 0 && spin(cs_buf, 1000) == 4000, "kernel32 SetCriticalSectionSpinCount");
    check(curr && curr(0, 0, in_val, nullptr, out_w, 32) > 0 && out_w[0] == '$', "kernel32 GetCurrencyFormatW");
    check(wow64 && wow64(out_w, 32) > 0 && out_w[0] == 'C', "kernel32 GetSystemWow64DirectoryW");
    check(ep && ep(pids, sizeof(pids), &ret_cb) == 1 && ret_cb == 4, "kernel32 K32EnumProcesses");
    check(resolve_fn<void*>("kernel32.dll", "K32GetModuleBaseNameA") &&
          resolve_fn<void*>("kernel32.dll", "K32GetMappedFileNameW") &&
          resolve_fn<void*>("dbghelp.dll", "SymGetModuleInfo64") &&
          resolve_fn<void*>("dbghelp.dll", "EnumerateLoadedModules64"),
          "K32* and dbghelp SymGetModuleInfo64/EnumerateLoadedModules64 resolve");
    check(mfe && mfe(nullptr, &mf_out, &mf_cnt) == 0 && mf_out == nullptr && mf_cnt == 0, "mf MFEnumDeviceSources");
    check(resolve_fn<void*>("amd_ags_x64.dll", "agsDriverExtensionsDX11_SetDiskShaderCacheEnabled") &&
          resolve_fn<void*>("amd_ags_x64.dll", "agsDriverExtensionsDX11_SetMaxAsyncCompileThreadCount") &&
          resolve_fn<void*>("d3dx11_43.dll", "D3DX11CompileFromMemory") &&
          resolve_fn<void*>("steam_api64.dll", "SteamInternal_GameServer_Init") &&
          resolve_fn<void*>("steam_api64.dll", "SteamAPI_ManualDispatch_GetAPICallResult"),
          "amd_ags / d3dx11 / steam_api64 queued imports resolve");
  }

  // 6. OpenGL glClearBufferSubData + GLU32 (Cube World tessellator, Wallpaper Engine, CSS)
  {
    using ErrFn = const u8* (TRT_GUEST_ABI*)(u32);
    using NewTessFn = void* (TRT_GUEST_ABI*)();
    using DelTessFn = void (TRT_GUEST_ABI*)(void*);
    using CbTessFn = void (TRT_GUEST_ABI*)(void*, u32, void*);
    using BegPolyFn = void (TRT_GUEST_ABI*)(void*, void*);
    using BegContFn = void (TRT_GUEST_ABI*)(void*);
    using VertFn = void (TRT_GUEST_ABI*)(void*, const double*, void*);
    auto gerr = resolve_fn<ErrFn>("glu32.dll", "gluErrorString");
    auto ntess = resolve_fn<NewTessFn>("glu32.dll", "gluNewTess");
    auto dtess = resolve_fn<DelTessFn>("glu32.dll", "gluDeleteTess");
    auto cbtess = resolve_fn<CbTessFn>("glu32.dll", "gluTessCallback");
    auto bpoly = resolve_fn<BegPolyFn>("glu32.dll", "gluTessBeginPolygon");
    auto bcont = resolve_fn<BegContFn>("glu32.dll", "gluTessBeginContour");
    auto vtx = resolve_fn<VertFn>("glu32.dll", "gluTessVertex");
    auto econt = resolve_fn<BegContFn>("glu32.dll", "gluTessEndContour");
    auto epoly = resolve_fn<BegContFn>("glu32.dll", "gluTessEndPolygon");
    check(resolve_fn<void*>("opengl32.dll", "glClearBufferSubData") != nullptr, "opengl32 glClearBufferSubData resolves");
    check(gerr && strcmp((const char*)gerr(0), "no error") == 0, "glu32 gluErrorString");
    check(resolve_fn<void*>("glu32.dll", "gluPerspective") && resolve_fn<void*>("glu32.dll", "gluSphere"), "glu32 perspective/quadrics resolve");
    struct TessState { int begins = 0; int verts = 0; int ends = 0; };
    TessState ts;
    auto on_begin = +[](u32, void* ud) TRT_GUEST_ABI { static_cast<TessState*>(ud)->begins++; };
    auto on_vert = +[](void*, void* ud) TRT_GUEST_ABI { static_cast<TessState*>(ud)->verts++; };
    auto on_end = +[](void* ud) TRT_GUEST_ABI { static_cast<TessState*>(ud)->ends++; };
    void* t = ntess ? ntess() : nullptr;
    if (t && cbtess && bpoly && bcont && vtx && econt && epoly && dtess) {
      cbtess(t, 100106u, (void*)on_begin);
      cbtess(t, 100107u, (void*)on_vert);
      cbtess(t, 100108u, (void*)on_end);
      bpoly(t, &ts);
      bcont(t);
      double p0[3] = {0,0,0}, p1[3] = {1,0,0}, p2[3] = {0,1,0};
      vtx(t, p0, p0); vtx(t, p1, p1); vtx(t, p2, p2);
      econt(t);
      epoly(t);
      dtess(t);
    }
    check(ts.begins == 1 && ts.verts == 3 && ts.ends == 1, "glu32 tessellator invokes begin/vertex/end callbacks");
  }

  // 7. GDI+ FontCollection & GDI WorldTransform
  {
    using NewColFn = i32 (TRT_GUEST_ABI*)(void**);
    using CntFn = i32 (TRT_GUEST_ABI*)(void*, i32*);
    using ListFn = i32 (TRT_GUEST_ABI*)(void*, i32, void**, i32*);
    using NameFn = i32 (TRT_GUEST_ABI*)(void*, u16*, u16);
    auto ncol = resolve_fn<NewColFn>("gdiplus.dll", "GdipNewInstalledFontCollection");
    auto fcnt = resolve_fn<CntFn>("gdiplus.dll", "GdipGetFontCollectionFamilyCount");
    auto flst = resolve_fn<ListFn>("gdiplus.dll", "GdipGetFontCollectionFamilyList");
    auto fnam = resolve_fn<NameFn>("gdiplus.dll", "GdipGetFamilyName");
    void* col = nullptr; i32 cnt = 0, found = 0; void* fam = nullptr; u16 name[32] = {};
    check(ncol && ncol(&col) == 0 && col && fcnt && fcnt(col, &cnt) == 0 && cnt == 1 &&
          flst && flst(col, 1, &fam, &found) == 0 && found == 1 && fam &&
          fnam && fnam(fam, name, 0) == 0 && name[0] == 'A',
          "gdiplus FontCollection enumerates family");

    using SetGmFn = int (TRT_GUEST_ABI*)(void*, int);
    using XfFn = int (TRT_GUEST_ABI*)(void*, float*);
    using SetXfFn = int (TRT_GUEST_ABI*)(void*, const float*);
    auto sgm = resolve_fn<SetGmFn>("gdi32.dll", "SetGraphicsMode");
    auto sxf = resolve_fn<SetXfFn>("gdi32.dll", "SetWorldTransform");
    auto gxf = resolve_fn<XfFn>("gdi32.dll", "GetWorldTransform");
    void* fake_dc = (void*)0x12340000;
    float in_xf[6] = {2.0f, 0.0f, 0.0f, 3.0f, 10.0f, 20.0f};
    float out_xf[6] = {};
    check(sgm && sgm(fake_dc, 2) == 1 && sxf && sxf(fake_dc, in_xf) == 1 &&
          gxf && gxf(fake_dc, out_xf) == 1 && out_xf[0] == 2.0f && out_xf[4] == 10.0f,
          "gdi32 SetGraphicsMode + SetWorldTransform/GetWorldTransform roundtrip");
  }

  // 8. WinMM real MMIO RIFF parsing (Call of Juarez Gunslinger)
  {
    using OpenAFn = void* (TRT_GUEST_ABI*)(const char*, void*, u32);
    using DescFn = u32 (TRT_GUEST_ABI*)(void*, void*, const void*, u32);
    using ReadFn = i32 (TRT_GUEST_ABI*)(void*, char*, i32);
    using AscFn = u32 (TRT_GUEST_ABI*)(void*, void*, u32);
    using CloseFn = u32 (TRT_GUEST_ABI*)(void*, u32);
    auto mopen = resolve_fn<OpenAFn>("winmm.dll", "mmioOpenA");
    auto mdesc = resolve_fn<DescFn>("winmm.dll", "mmioDescend");
    auto mread = resolve_fn<ReadFn>("winmm.dll", "mmioRead");
    auto masc = resolve_fn<AscFn>("winmm.dll", "mmioAscend");
    auto mclose = resolve_fn<CloseFn>("winmm.dll", "mmioClose");
    // Build a minimal 28-byte RIFF/WAVE memory buffer with a 4-byte "fmt " chunk
    u8 riff[28] = {
      'R','I','F','F', 20,0,0,0, 'W','A','V','E',
      'f','m','t',' ', 4,0,0,0,  1,2,3,4,
      'd','a','t','a'
    };
    u8 mmioinfo[72] = {};
    u32 fcc_mem = 0x204D454Du;
    i32 cch = (i32)sizeof(riff);
    void* pch = riff;
    memcpy(mmioinfo + 4, &fcc_mem, 4);
    memcpy(mmioinfo + 24, &cch, 4);
    memcpy(mmioinfo + 32, &pch, sizeof(void*));
    void* h = mopen ? mopen(nullptr, mmioinfo, 0) : nullptr;
    struct { u32 ckid, cksize, fcc, off, flags; } ck_riff = {}, ck_fmt = {};
    ck_riff.fcc = 0x45564157u;  // 'WAVE'
    ck_fmt.ckid = 0x20746D66u;  // 'fmt '
    u8 payload[4] = {};
    bool ok = h && mdesc && mread && masc && mclose &&
              mdesc(h, &ck_riff, nullptr, 0x20u) == 0 &&
              mdesc(h, &ck_fmt, &ck_riff, 0x10u) == 0 &&
              ck_fmt.cksize == 4 &&
              mread(h, (char*)payload, 4) == 4 &&
              payload[0] == 1 && payload[3] == 4 &&
              masc(h, &ck_fmt, 0) == 0 &&
              mclose(h, 0) == 0;
    check(ok, "winmm mmioOpenA/Descend/Read/Ascend/Close parses RIFF WAVE memory stream");
  }

  // 9. MSVCRT _dup + MSVCP140 / MSVCP140_1 (NBA 2K20, Spider-Man, Metro 2033, ps3 emulator)
  {
    check(resolve_fn<void*>("msvcrt.dll", "_dup") != nullptr, "msvcrt _dup resolves");
    using PmrFn = void* (TRT_GUEST_ABI*)();
    auto pmr = resolve_fn<PmrFn>("msvcp140_1.dll", "_Aligned_get_default_resource");
    bool pmr_ok = false;
    if (pmr) {
      void* res = pmr();
      if (res) {
        void** vtbl = *(void***)res;
        auto do_alloc = (void* (TRT_GUEST_ABI*)(void*, size_t, size_t))vtbl[1];
        auto do_dealloc = (void (TRT_GUEST_ABI*)(void*, void*, size_t, size_t))vtbl[2];
        void* p = do_alloc(res, 64, 32);
        if (p && ((uintptr_t)p % 32) == 0) {
          pmr_ok = true;
          do_dealloc(res, p, 64, 32);
        }
      }
    }
    check(pmr_ok, "msvcp140_1 _Aligned_get_default_resource allocates aligned memory");
    check(resolve_fn<void*>("msvcp140.dll", "??_7ios_base@std@@6B@") &&
          resolve_fn<void*>("msvcp140.dll", "?peek@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAHXZ") &&
          resolve_fn<void*>("msvcp140.dll", "?_Ios_base_dtor@ios_base@std@@CAXPEAV12@@Z") &&
          resolve_fn<void*>("msvcp140.dll", "?_Fiopen@std@@YAPEAU_iobuf@@PEB_WHH@Z") &&
          resolve_fn<void*>("msvcp140.dll", "?widen@?$ctype@_W@std@@QEBA_WD@Z") &&
          resolve_fn<void*>("msvcp140.dll", "_Mbrtowc"),
          "msvcp140 NBA 2K20 / Spider-Man / Metro 2033 / OpenTTD exports resolve");
  }
}


static void test_sweep2_patterns() {
  // 1. Balatro / Gravity Circuit (LuaJIT x64): VirtualAlloc with a low-2GB hint
  //    (< 0x80000000) must NEVER fall back to an address >= 0x80000000.
  {
    using VAlloc = void*(TRT_GUEST_ABI*)(void*, u64, u32, u32);
    using VFree = i32(TRT_GUEST_ABI*)(void*, u64, u32);
    using GetErr = u32(TRT_GUEST_ABI*)();
    auto va = resolve_fn<VAlloc>("kernel32.dll", "VirtualAlloc");
    auto vf = resolve_fn<VFree>("kernel32.dll", "VirtualFree");
    auto gle = resolve_fn<GetErr>("kernel32.dll", "GetLastError");
    check(va && vf && gle, "Sweep #2: VirtualAlloc/VirtualFree/GetLastError resolved");
    if (va && vf && gle) {
      // Probe an unmapped low-2GB address (0x00010000 is typically reserved/unusable on Linux/Windows)
      void* p = va(reinterpret_cast<void*>(static_cast<uintptr_t>(0x00010000ULL)),
                   65536ULL, 0x3000u /*MEM_COMMIT|MEM_RESERVE*/, 0x04u /*PAGE_READWRITE*/);
      if (p) {
        check(reinterpret_cast<uintptr_t>(p) + 65536ULL <= 0x80000000ULL,
              "Sweep #2: VirtualAlloc low-2GB hint returned address strictly below 2 GB");
        vf(p, 0, 0x8000u /*MEM_RELEASE*/);
      } else {
        check(gle() == 487u /*ERROR_INVALID_ADDRESS*/,
              "Sweep #2: VirtualAlloc low-2GB hint failure sets ERROR_INVALID_ADDRESS (487)");
      }
    }
  }

  // 2. Worms Crazy Golf (v0.2.54.0 code-19) msvcr80.dll & POSTAL 2 msvcr120.dll
  {
    using MemmoveS = i32(TRT_GUEST_ABI*)(void*, u64, const void*, u64);
    using HeapChk = i32(TRT_GUEST_ABI*)();
    using PtrCodec = void*(TRT_GUEST_ABI*)(void*);
    using AscTime = char*(TRT_GUEST_ABI*)(const struct tm*);
    using ShowMode = u16(TRT_GUEST_ABI*)();
    auto mms = resolve_fn<MemmoveS>("msvcr80.dll", "memmove_s");
    auto hc = resolve_fn<HeapChk>("msvcr80.dll", "_heapchk");
    auto enc = resolve_fn<PtrCodec>("msvcr80.dll", "_encode_pointer");
    auto dec = resolve_fn<PtrCodec>("msvcr80.dll", "_decode_pointer");
    auto asc = resolve_fn<AscTime>("msvcr80.dll", "asctime");
    check(mms && hc && enc && dec && asc, "Sweep #2: msvcr80 core helpers resolved");
    if (mms && hc && enc && dec && asc) {
      char buf[16] = "abcdef";
      check(mms(buf + 2, 14, buf, 4) == 0 && memcmp(buf, "ababcd", 6) == 0,
            "Sweep #2: msvcr80!memmove_s handles overlapping move");
      check(mms(buf, 2, buf, 4) == 34, "Sweep #2: msvcr80!memmove_s rejects ERANGE");
      check(hc() == -2, "Sweep #2: msvcr80!_heapchk returns _HEAPOK (-2)");
      void* sentinel = reinterpret_cast<void*>(static_cast<uintptr_t>(0x12345678ULL));
      check(dec(enc(sentinel)) == sentinel && enc(sentinel) != sentinel,
            "Sweep #2: msvcr80!_encode_pointer/_decode_pointer round-trip");
      struct tm t{};
      t.tm_year = 126; t.tm_mon = 11; t.tm_mday = 18; t.tm_wday = 5;
      t.tm_hour = 16; t.tm_min = 30; t.tm_sec = 0;
      const char* s = asc(&t);
      check(s && strstr(s, "Dec 18 16:30:00 2026") != nullptr,
            "Sweep #2: msvcr80!asctime formats timestamp");
    }
    for (const char* sym : {"fopen", "fclose", "fread", "fwrite", "fseek", "ftell",
                            "qsort", "bsearch", "memmove", "abort", "exit", "_itoa",
                            "_ltoa", "_gmtime64", "_stat64i32", "_beginthread",
                            "_beginthreadex", "_except_handler3", "_amsg_exit",
                            "?terminate@@YAXXZ",
                            "?_set_se_translator@@YAP6AXIPAU_EXCEPTION_POINTERS@@@ZP6AXI0@Z@Z"}) {
      check(resolve_fn<void*>("msvcr80.dll", sym) != nullptr,
            "Sweep #2: msvcr80 export resolved");
    }
    auto swm = resolve_fn<ShowMode>("msvcr120.dll", "__crtGetShowWindowMode");
    check(swm && swm() == 1, "Sweep #2: msvcr120!__crtGetShowWindowMode returns SW_SHOWNORMAL");
    check(resolve_fn<void*>("msvcr120.dll", "_XcptFilter") != nullptr &&
          resolve_fn<void*>("msvcr120.dll", "_invoke_watson") != nullptr,
          "Sweep #2: msvcr120 POSTAL 2 exports resolved");
  }

  // 3. Rigs of Rods & ElyPrismLauncher (code-11): MSVCP140 & AUTHZ.dll
  {
    check(resolve_fn<void*>("msvcp140.dll",
                             "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@PEBX@Z") != nullptr,
          "Sweep #2: msvcp140 basic_ostream::operator<<(const void*) resolved");
    check(resolve_fn<void*>("msvcp140.dll", "?rdstate@ios_base@std@@QEBAHXZ") != nullptr,
          "Sweep #2: msvcp140 ios_base::rdstate resolved");
    check(resolve_fn<void*>("msvcp140.dll",
                             "?pubsetbuf@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAPEAV12@PEAD_J@Z") != nullptr,
          "Sweep #2: msvcp140 basic_streambuf::pubsetbuf resolved");

    struct AuthzReq { u32 desired; void* sid; void* otl; u32 otl_len; void* opt; };
    struct AuthzRep { u32 len; u32* granted; u32* sacl; u32* err; };
    using InitRM = i32(TRT_GUEST_ABI*)(u32, void*, void*, void*, const u16*, void**);
    using FreeRM = i32(TRT_GUEST_ABI*)(void*);
    using InitCtxSid = i32(TRT_GUEST_ABI*)(u32, void*, void*, void*, u64, void*, void**);
    using FreeCtx = i32(TRT_GUEST_ABI*)(void*);
    using AccessChk = i32(TRT_GUEST_ABI*)(u32, void*, const AuthzReq*, void*, void*, void*, u32, AuthzRep*, void**);
    auto init_rm = resolve_fn<InitRM>("authz.dll", "AuthzInitializeResourceManager");
    auto free_rm = resolve_fn<FreeRM>("authz.dll", "AuthzFreeResourceManager");
    auto init_ctx = resolve_fn<InitCtxSid>("authz.dll", "AuthzInitializeContextFromSid");
    auto free_ctx = resolve_fn<FreeCtx>("authz.dll", "AuthzFreeContext");
    auto acc_chk = resolve_fn<AccessChk>("authz.dll", "AuthzAccessCheck");
    check(init_rm && free_rm && init_ctx && free_ctx && acc_chk &&
          resolve_fn<void*>("authz.dll", "AuthzInitializeContextFromToken") != nullptr,
          "Sweep #2: authz.dll exports resolved");
    if (init_rm && free_rm && init_ctx && free_ctx && acc_chk) {
      void* rm = nullptr;
      void* ctx = nullptr;
      check(init_rm(1u, nullptr, nullptr, nullptr, nullptr, &rm) == 1 && rm != nullptr,
            "Sweep #2: AuthzInitializeResourceManager succeeds");
      check(init_ctx(0u, nullptr, rm, nullptr, 0u, nullptr, &ctx) == 1 && ctx != nullptr,
            "Sweep #2: AuthzInitializeContextFromSid succeeds");
      AuthzReq req{0x02000000u /*MAXIMUM_ALLOWED*/, nullptr, nullptr, 0u, nullptr};
      u32 granted = 0, err = 99;
      AuthzRep rep{1u, &granted, nullptr, &err};
      check(acc_chk(0u, ctx, &req, nullptr, nullptr, nullptr, 0u, &rep, nullptr) == 1 &&
            granted == 0x001F01FFu && err == 0u,
            "Sweep #2: AuthzAccessCheck grants MAXIMUM_ALLOWED");
      check(free_ctx(ctx) == 1 && free_ctx(ctx) == 0,
            "Sweep #2: AuthzFreeContext frees once and rejects double-free");
      check(free_rm(rm) == 1 && free_rm(rm) == 0,
            "Sweep #2: AuthzFreeResourceManager frees once and rejects double-free");
    }
  }
}


// =========================================================================
// Sweep #3 regression tests: msvcr70/71/80/90/100/110/120 CRT helpers,
// msvcp80/100/120, uxtheme!SetThemeAppProperties, x3daudio1_0..1_3 + stdcall,
// winmm!sndPlaySoundA/W, d3dx10_40..42 math, d3dx9 mesh/PRT, d3dxof,
// mmdevapi!#17, and api-ms-win-rtcore-ntuser apiset forwarding.
// =========================================================================
static void test_sweep3_patterns(void) {
  // 1. msvcr90.dll (gd_data), msvcr100.dll (Call of Juarez / Poker Night 2),
  //    msvcr120.dll (POSTAL 2), msvcr80.dll (Worms Crazy Golf)
  {
    void* p_strtod = trt_resolve_export("msvcr100.dll", "strtod", 0);
    check(p_strtod != nullptr, "msvcr100!strtod resolves");
    if (p_strtod) {
      using fn_t = double (TRT_GUEST_ABI*)(const char*, char**);
      char* end = nullptr;
      double v = reinterpret_cast<fn_t>(p_strtod)("3.25xyz", &end);
      check(v > 3.24 && v < 3.26 && end && strcmp(end, "xyz") == 0,
            "msvcr100!strtod parses double + endptr");
    }
    void* p_wtoi = trt_resolve_export("msvcr100.dll", "_wtoi", 0);
    check(p_wtoi != nullptr, "msvcr100!_wtoi resolves");
    if (p_wtoi) {
      using fn_t = i32 (TRT_GUEST_ABI*)(const u16*);
      const u16 w[] = {'-', '4', '2', 0};
      check(reinterpret_cast<fn_t>(p_wtoi)(w) == -42, "msvcr100!_wtoi parses -42");
    }
    void* p_strupr = trt_resolve_export("msvcr100.dll", "_strupr", 0);
    check(p_strupr != nullptr, "msvcr100!_strupr resolves");
    if (p_strupr) {
      using fn_t = char* (TRT_GUEST_ABI*)(char*);
      char s[] = "hello123";
      reinterpret_cast<fn_t>(p_strupr)(s);
      check(strcmp(s, "HELLO123") == 0, "msvcr100!_strupr uppercases ASCII");
    }
    void* p_i64toa = trt_resolve_export("msvcr100.dll", "_i64toa", 0);
    check(p_i64toa != nullptr, "msvcr100!_i64toa resolves");
    if (p_i64toa) {
      using fn_t = char* (TRT_GUEST_ABI*)(i64, char*, int);
      char buf[32] = {};
      reinterpret_cast<fn_t>(p_i64toa)(-123456789LL, buf, 10);
      check(strcmp(buf, "-123456789") == 0, "msvcr100!_i64toa formats negative 64-bit int");
    }
    void* p_makepath = trt_resolve_export("msvcr100.dll", "_makepath_s", 0);
    check(p_makepath != nullptr, "msvcr100!_makepath_s resolves");
    if (p_makepath) {
      using fn_t = i32 (TRT_GUEST_ABI*)(char*, u64, const char*, const char*, const char*, const char*);
      char out[64] = {};
      i32 rc = reinterpret_cast<fn_t>(p_makepath)(out, sizeof(out), "C", "\\games", "save", "dat");
      check(rc == 0 && strcmp(out, "C:\\games\\save.dat") == 0, "msvcr100!_makepath_s builds path");
    }
    check(trt_resolve_export("msvcr90.dll", "strncmp", 0) != nullptr, "msvcr90!strncmp resolves");
    check(trt_resolve_export("msvcr90.dll", "_encode_pointer", 0) != nullptr, "msvcr90!_encode_pointer resolves");
    check(trt_resolve_export("msvcr90.dll", "_except_handler4_common", 0) != nullptr, "msvcr90!_except_handler4_common resolves");
    check(trt_resolve_export("msvcr110.dll", "memcpy", 0) != nullptr, "msvcr110!memcpy resolves");
    check(trt_resolve_export("msvcr120.dll", "_calloc_crt", 0) != nullptr, "msvcr120!_calloc_crt resolves");
    check(trt_resolve_export("msvcr120.dll", "__crtUnhandledException", 0) != nullptr, "msvcr120!__crtUnhandledException resolves");
    check(trt_resolve_export("msvcr120.dll", "_gmtime64_s", 0) != nullptr, "msvcr120!_gmtime64_s resolves");
    check(trt_resolve_export("msvcr120.dll", "memcpy_s", 0) != nullptr, "msvcr120!memcpy_s resolves");
    check(trt_resolve_export("msvcr80.dll", "_invalid_parameter_noinfo", 0) != nullptr, "msvcr80!_invalid_parameter_noinfo resolves");
  }

  // 2. msvcp80.dll (Worms Crazy Golf v0.2.54.0 + Splinter Cell Conviction), msvcp100.dll, msvcp120.dll
  {
    void* p_ctor = trt_resolve_export("msvcp80.dll", "??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@PBD@Z", 0);
    void* p_cstr = trt_resolve_export("msvcp80.dll", "?c_str@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEPBDXZ", 0);
    void* p_dtor = trt_resolve_export("msvcp80.dll", "??1?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@XZ", 0);
    check(p_ctor && p_cstr && p_dtor, "msvcp80 basic_string<char> ctor/c_str/dtor resolve");
    if (p_ctor && p_cstr && p_dtor) {
      alignas(8) u8 str_obj[64] = {};
      using ctor_t = void* (TRT_GUEST_ABI*)(void*, const char*);
      using cstr_t = const char* (TRT_GUEST_ABI*)(const void*);
      using dtor_t = void (TRT_GUEST_ABI*)(void*);
      reinterpret_cast<ctor_t>(p_ctor)(str_obj, "worms_golf_test");
      const char* s = reinterpret_cast<cstr_t>(p_cstr)(str_obj);
      check(s && strcmp(s, "worms_golf_test") == 0, "msvcp80 basic_string round-trips SSO string");
      reinterpret_cast<dtor_t>(p_dtor)(str_obj);
    }
    check(trt_resolve_export("msvcp80.dll", "?allocate@?$allocator@D@std@@QAEPADI@Z", 0) != nullptr,
          "msvcp80 allocator::allocate resolves");
    check(trt_resolve_export("msvcp100.dll", "?_Xout_of_range@std@@YAXPBD@Z", 0) != nullptr,
          "msvcp100 PE32 _Xout_of_range resolves");
    check(trt_resolve_export("msvcp100.dll", "?_Xlength_error@std@@YAXPBD@Z", 0) != nullptr,
          "msvcp100 PE32 _Xlength_error resolves");
    check(trt_resolve_export("msvcp120.dll", "?_Winerror_map@std@@YAPBDH@Z", 0) != nullptr,
          "msvcp120 PE32 _Winerror_map resolves");
    check(trt_resolve_export("msvcp120.dll", "?_Syserror_map@std@@YAPBDH@Z", 0) != nullptr,
          "msvcp120 PE32 _Syserror_map resolves");
    check(trt_resolve_export("msvcp120.dll", "??0_Lockit@std@@QAE@H@Z", 0) != nullptr,
          "msvcp120 PE32 _Lockit ctor resolves");
  }


  // Run 417: msvcp60.dll (VC6) - Syberia basic_string surface + small APIs.
  {
    trt_bridge_register_msvcp60();
    const char* names[] = {
      "??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@PBDABV?$allocator@D@2@@Z",
      "?_Xran@std@@YAXXZ",
      "?_Freeze@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@AAEXXZ",
      "?assign@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@ABV12@II@Z",
      "?npos@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@2IB",
      "?erase@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@II@Z",
      "?_Eos@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@AAEXI@Z",
      "?assign@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@PBDI@Z",
      "?_Copy@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@AAEXI@Z",
      "?append@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@ID@Z",
      "?_Refcnt@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@AAEAAEPBD@Z",
      "?_Grow@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@AAE_NI_N@Z",
      "?max_size@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIXZ",
      "?_Xlen@std@@YAXXZ",
      "?_Tidy@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@AAEX_N@Z",
      "??8std@@YA_NABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@0@PBD@Z",
    };
    bool all = true;
    for (const char* n : names)
      all = all && trt_resolve_export("msvcp60.dll", n, 0) != nullptr;
    check(all, "run417 msvcp60 Syberia imports resolve");
    const u32* npos = (const u32*)trt_resolve_export("msvcp60.dll",
        "?npos@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@2IB", 0);
    check(npos && *npos == 0xFFFFFFFFu, "run417 msvcp60 npos data export");
    using ctor_t = void* (TRT_GUEST_ABI*)(void*, const char*, const void*);
    using append_t = void* (TRT_GUEST_ABI*)(void*, u32, int);
    using assign_t = void* (TRT_GUEST_ABI*)(void*, const char*, u32);
    using erase_t = void* (TRT_GUEST_ABI*)(void*, u32, u32);
    using cstr_t = const char* (TRT_GUEST_ABI*)(const void*);
    using eq_t = int (TRT_GUEST_ABI*)(const void*, const char*);
    using dtor_t = void (TRT_GUEST_ABI*)(void*);
    auto p_ctor = (ctor_t)trt_resolve_export("msvcp60.dll",
        "??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@PBDABV?$allocator@D@2@@Z", 0);
    auto p_append = (append_t)trt_resolve_export("msvcp60.dll",
        "?append@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@ID@Z", 0);
    auto p_assign = (assign_t)trt_resolve_export("msvcp60.dll",
        "?assign@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@PBDI@Z", 0);
    auto p_erase = (erase_t)trt_resolve_export("msvcp60.dll",
        "?erase@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@II@Z", 0);
    auto p_cstr = (cstr_t)trt_resolve_export("msvcp60.dll",
        "?c_str@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEPBDXZ", 0);
    auto p_eq = (eq_t)trt_resolve_export("msvcp60.dll",
        "??8std@@YA_NABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@0@PBD@Z", 0);
    auto p_dtor = (dtor_t)trt_resolve_export("msvcp60.dll",
        "??1?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@XZ", 0);
    if (p_ctor && p_append && p_assign && p_erase && p_cstr && p_eq && p_dtor) {
      alignas(8) u8 obj[64] = {};
      p_ctor(obj, "syberia", nullptr);
      check(p_eq(obj, "syberia") == 1 && p_eq(obj, "syberib") == 0,
            "run417 msvcp60 ctor + operator== round-trip");
      p_append(obj, 3, '!');
      check(strcmp(p_cstr(obj), "syberia!!!") == 0,
            "run417 msvcp60 append(count,char)");
      p_erase(obj, 7, 3);
      check(strcmp(p_cstr(obj), "syberia") == 0, "run417 msvcp60 erase");
      p_assign(obj, "valadilene", 4);
      check(strcmp(p_cstr(obj), "vala") == 0, "run417 msvcp60 assign(ptr,count)");
      p_dtor(obj);
      check(strcmp(p_cstr(obj), "") == 0, "run417 msvcp60 dtor resets to nullstr");
    }
    check(trt_resolve_export("user32.dll", "SetDialogDpiChangeBehavior", 0) != nullptr &&
          trt_resolve_export("user32.dll", "GetDialogDpiChangeBehavior", 0) != nullptr,
          "run417 dialog DPI behavior resolves");
    using set_dpi_t = int (TRT_STDCALL*)(void*, u32, u32);
    auto p_set_dpi = (set_dpi_t)trt_resolve_export("user32.dll",
        "SetDialogDpiChangeBehavior", 0);
    check(p_set_dpi && p_set_dpi(nullptr, 0xF, 0xF) == 0,
          "run417 SetDialogDpiChangeBehavior invalid hwnd fails");
    check(trt_resolve_export("kernel32.dll", "GetSystemWindowsDirectoryW", 0) != nullptr,
          "run417 GetSystemWindowsDirectoryW resolves");
    using gswd_t = u32 (TRT_STDCALL*)(u16*, u32);
    auto p_gswd = (gswd_t)trt_resolve_export("kernel32.dll",
        "GetSystemWindowsDirectoryW", 0);
    if (p_gswd) {
      u16 buf[64] = {};
      const u32 need = p_gswd(nullptr, 0);
      const u32 got = p_gswd(buf, 64);
      check(need == got + 1 && got == 10 && buf[0] == 'C' && buf[2] == '\\',
            "run417 GetSystemWindowsDirectoryW sizing + path");
    }
    check(trt_resolve_export("msvcrt.dll", "_strcmpi", 0) != nullptr &&
          trt_resolve_export("msvcrt.dll", "raise", 0) != nullptr,
          "run417 msvcrt _strcmpi/raise resolve");
    using strcmpi_t = i32 (TRT_GUEST_ABI*)(const char*, const char*);
    auto p_strcmpi = (strcmpi_t)trt_resolve_export("msvcrt.dll", "_strcmpi", 0);
    check(p_strcmpi && p_strcmpi("Syberia", "SYBERIA") == 0 &&
          p_strcmpi("abc", "abd") < 0, "run417 _strcmpi case-insensitive");
  }

  // Run 418: honest gap batch (rpcs3 / Door Kickers 2 / Hotline Miami /
  // BatteryInfoView named surfaces). ilomilo vccorlib110 remains queued.
  {
    struct named { const char* mod; const char* fn; };
    const named names[] = {
        {"winmm.dll", "midiInPrepareHeader"},
        {"winmm.dll", "midiInUnprepareHeader"},
        {"winmm.dll", "midiInAddBuffer"},
        {"kernel32.dll", "EnumResourceTypesW"},
        {"kernel32.dll", "EnumResourceTypesA"},
        {"comctl32.dll", "ImageList_Read"},
        {"comctl32.dll", "ImageList_Write"},
        {"cfgmgr32.dll", "CM_Open_DevNode_Key"},
        {"setupapi.dll", "CM_Open_DevNode_Key"},
        {"dnsapi.dll", "DnsQueryEx"},
        {"pdh.dll", "PdhGetFormattedCounterArrayW"},
        {"pdh.dll", "PdhGetFormattedCounterArrayA"},
    };
    bool all = true;
    for (const named& n : names)
      all = all && trt_resolve_export(n.mod, n.fn, 0) != nullptr;
    check(all, "run418 gap batch imports resolve");
    using midi_t = u32 (TRT_GUEST_ABI*)(void*, void*, u32);
    auto p_midi = (midi_t)trt_resolve_export("winmm.dll",
                                             "midiInAddBuffer", 0);
    check(p_midi && p_midi(nullptr, nullptr, 0) == 5,
          "run418 midiInAddBuffer no-device INVALHANDLE");
    using cm_t = i32 (TRT_GUEST_ABI*)(u32, u32, u32, u32, void**, u32);
    auto p_cm = (cm_t)trt_resolve_export("cfgmgr32.dll",
                                         "CM_Open_DevNode_Key", 0);
    void* hk = (void*)(uintptr_t)0x1234;
    check(p_cm && p_cm(0, 0, 0, 0, &hk, 0) == 0x1B && hk == nullptr &&
              p_cm(0, 0, 0, 0, nullptr, 0) == 0x03,
          "run418 CM_Open_DevNode_Key CR_NO_REGISTRY_HANDLE");
    using dns_t = u32 (TRT_GUEST_ABI*)(const u8*, u8*, void*);
    auto p_dns = (dns_t)trt_resolve_export("dnsapi.dll", "DnsQueryEx", 0);
    check(p_dns && p_dns(nullptr, nullptr, nullptr) == 87,
          "run418 DnsQueryEx null request ERROR_INVALID_PARAMETER");
    using ilw_t = int (TRT_GUEST_ABI*)(void*, void*);
    auto p_ilw = (ilw_t)trt_resolve_export("comctl32.dll",
                                           "ImageList_Write", 0);
    check(p_ilw && p_ilw(nullptr, nullptr) == 0,
          "run418 ImageList_Write invalid list FALSE");
    using ert_t = int (TRT_STDCALL*)(void*, void*, i64);
    auto p_ert = (ert_t)trt_resolve_export("kernel32.dll",
                                           "EnumResourceTypesW", 0);
    check(p_ert && p_ert(nullptr, nullptr, 0) == 0,
          "run418 EnumResourceTypesW null callback FALSE");
    using pdh_t = i32 (TRT_GUEST_ABI*)(void*, u32, u32*, u32*, void*);
    auto p_pdh = (pdh_t)trt_resolve_export(
        "pdh.dll", "PdhGetFormattedCounterArrayW", 0);
    u32 bs = 0, ic = 0;
    check(p_pdh && p_pdh(nullptr, 0x200, &bs, &ic, nullptr) ==
                       (i32)0xC0000BBDu,
          "run418 PdhGetFormattedCounterArrayW bad counter invalid");
  }

  // Run 376: msvcp90.dll (VS2008) - Novetus + Dont Starve Together.
  {
    trt_bridge_register_msvcp90();
    const char* names[] = {
      "??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@XZ",
      "??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@PBD@Z",
      "?append@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@PBD@Z",
      "?erase@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@II@Z",
      "?find@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIPBDII@Z",
      "??0?$basic_ostringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@H@Z",
      "?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHPBDH@Z",
      "?_Lock@_Mutex@std@@QAEXXZ",
      "?max@?$numeric_limits@K@std@@SAKXZ",
      "?_BADOFF@std@@3JB",
    };
    bool all = true;
    for (const char* n : names)
      all = all && trt_resolve_export("msvcp90.dll", n, 0) != nullptr;
    check(all, "msvcp90 core imports resolve");
    using ctor_t = void* (TRT_GUEST_ABI*)(void*, const char*);
    using append_t = void* (TRT_GUEST_ABI*)(void*, const char*);
    using cstr_t = const char* (TRT_GUEST_ABI*)(const void*);
    using dtor_t = void (TRT_GUEST_ABI*)(void*);
    auto p_ctor = (ctor_t)trt_resolve_export("msvcp90.dll",
        "??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@PBD@Z", 0);
    auto p_append = (append_t)trt_resolve_export("msvcp90.dll",
        "?append@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@PBD@Z", 0);
    auto p_cstr = (cstr_t)trt_resolve_export("msvcp90.dll",
        "?c_str@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEPBDXZ", 0);
    auto p_dtor = (dtor_t)trt_resolve_export("msvcp90.dll",
        "??1?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@XZ", 0);
    if (p_ctor && p_append && p_cstr && p_dtor) {
      alignas(8) u8 obj[64] = {};
      p_ctor(obj, "dont_starve_");
      p_append(obj, "together_0123456789");
      const char* s = p_cstr(obj);
      check(s && strcmp(s, "dont_starve_together_0123456789") == 0,
            "msvcp90 basic_string append crosses SSO boundary");
      p_dtor(obj);
    }
    // ostringstream << int << string, then str()
    using oss_ctor_t = void* (TRT_GUEST_ABI*)(void*, int);
    using put_int_t = void* (TRT_GUEST_ABI*)(void*, int);
    using oss_str_t = void* (TRT_GUEST_ABI*)(void*, void*);
    auto p_oss = (oss_ctor_t)trt_resolve_export("msvcp90.dll",
        "??0?$basic_ostringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@H@Z", 0);
    auto p_put = (put_int_t)trt_resolve_export("msvcp90.dll",
        "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@H@Z", 0);
    auto p_str = (oss_str_t)trt_resolve_export("msvcp90.dll",
        "?str@?$basic_ostringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBE?AV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@2@XZ", 0);
    if (p_oss && p_put && p_cstr && p_str && p_dtor) {
      alignas(8) u8 oss[128] = {};
      alignas(8) u8 out[64] = {};
      p_oss(oss, 0);
      p_put(oss, 376);
      p_str(oss, out);
      const char* s = p_cstr(out);
      check(s && strcmp(s, "376") == 0, "msvcp90 ostringstream str() round-trips");
      p_dtor(out);
    }
    // Run 377: Batman msvcp100 iostream set resolves (31 names;
    // spot-check the ctor/dtor/endl/data/vtable shapes).
    check(trt_resolve_export("msvcp100.dll",
            "??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z", 0) != nullptr &&
          trt_resolve_export("msvcp100.dll",
            "??1?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAE@XZ", 0) != nullptr &&
          trt_resolve_export("msvcp100.dll",
            "?endl@std@@YAAAV?$basic_ostream@DU?$char_traits@D@std@@@1@AAV21@@Z", 0) != nullptr &&
          trt_resolve_export("msvcp100.dll", "?_BADOFF@std@@3_JB", 0) != nullptr &&
          trt_resolve_export("msvcp100.dll",
            "??_7?$basic_ios@DU?$char_traits@D@std@@@std@@6B@", 0) != nullptr &&
          trt_resolve_export("msvcp100.dll",
            "?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAE_JPBD_J@Z", 0) != nullptr,
          "run377 msvcp100 iostream set resolves (Batman)");
    // Run 377: Win32 atom table round-trip (Portal/Syberia) + LocalSize.
    {
      using atom_a_t = u32 (TRT_GUEST_ABI*)(const char*);
      using atom_del_t = u32 (TRT_GUEST_ABI*)(u32);
      using atom_name_t = u32 (TRT_GUEST_ABI*)(u32, char*, u32);
      auto p_add = (atom_a_t)trt_resolve_export("kernel32.dll", "AddAtomA", 0);
      auto p_find = (atom_a_t)trt_resolve_export("kernel32.dll", "FindAtomA", 0);
      auto p_del = (atom_del_t)trt_resolve_export("kernel32.dll", "DeleteAtom", 0);
      auto p_name = (atom_name_t)trt_resolve_export("kernel32.dll", "GetAtomNameA", 0);
      check(p_add && p_find && p_del && p_name,
            "run377 local atom set resolves (Syberia)");
      if (p_add && p_find && p_del && p_name) {
        const u32 a1 = p_add("TiramisuRun377Atom");
        const u32 a2 = p_add("tiramisuRUN377atom");  // case-insensitive
        check(a1 >= 1 && a1 <= 0xBFFF && a1 == a2, "run377 local atom add is case-insensitive");
        check(p_find("TIRAMISURUN377ATOM") == a1, "run377 local atom find");
        char buf[64] = {};
        const u32 n = p_name(a1, buf, sizeof(buf));
        check(n == 18 && strcmp(buf, "TiramisuRun377Atom") == 0,
              "run377 local atom name keeps first casing");
        check(p_del(a1) == 0 && p_find("TiramisuRun377Atom") == a1,
              "run377 local atom refcount holds after one delete");
        check(p_del(a1) == 0 && p_find("TiramisuRun377Atom") == 0,
              "run377 local atom gone after last delete");
        check(p_add("#1234") == 1234, "run377 integer atom parses");
      }
      check(trt_resolve_export("kernel32.dll", "LocalSize", 0) != nullptr,
            "run377 LocalSize resolves (TLOU)");
    }
    check(trt_resolve_export("winmm.dll", "mixerGetNumDevs", 0) != nullptr &&
          trt_resolve_export("winmm.dll", "mixerOpen", 0) != nullptr &&
          trt_resolve_export("winmm.dll", "waveOutGetID", 0) != nullptr,
          "winmm mixer set + waveOutGetID resolve (Sven Co-op)");
  }

  // 3. uxtheme.dll SetThemeAppProperties / GetThemeAppProperties (FNAF 1/4/Fnac)
  {
    void* p_set = trt_resolve_export("uxtheme.dll", "SetThemeAppProperties", 0);
    void* p_get = trt_resolve_export("uxtheme.dll", "GetThemeAppProperties", 0);
    check(p_set && p_get, "uxtheme SetThemeAppProperties/GetThemeAppProperties resolve");
    if (p_set && p_get) {
      using set_t = void (TRT_GUEST_ABI*)(u32);
      using get_t = u32 (TRT_GUEST_ABI*)(void);
      reinterpret_cast<set_t>(p_set)(0x5u);
      check(reinterpret_cast<get_t>(p_get)() == 0x5u, "uxtheme theme app properties round-trip");
      reinterpret_cast<set_t>(p_set)(0x3u);
    }
  }

  // 4. x3daudio1_2.dll + stdcall-decorated exports (Dark Sector)
  {
    check(trt_resolve_export("x3daudio1_2.dll", "X3DAudioInitialize", 0) != nullptr,
          "x3daudio1_2!X3DAudioInitialize resolves");
    check(trt_resolve_export("x3daudio1_2.dll", "_X3DAudioInitialize@12", 0) != nullptr,
          "x3daudio1_2!_X3DAudioInitialize@12 resolves");
    check(trt_resolve_export("x3daudio1_2.dll", "_X3DAudioCalculate@20", 0) != nullptr,
          "x3daudio1_2!_X3DAudioCalculate@20 resolves");
  }

  // 5. winmm.dll sndPlaySoundA / sndPlaySoundW (Hotline Miami)
  {
    check(trt_resolve_export("winmm.dll", "sndPlaySoundA", 0) != nullptr, "winmm!sndPlaySoundA resolves");
    check(trt_resolve_export("winmm.dll", "sndPlaySoundW", 0) != nullptr, "winmm!sndPlaySoundW resolves");
  }

  // 6. d3dx10_41.dll math + d3dx9_41.dll mesh/PRT + d3dxof.dll!DirectXFileCreate
  {
    check(trt_resolve_export("d3dx10_41.dll", "D3DXVec3Normalize", 0) != nullptr,
          "d3dx10_41!D3DXVec3Normalize resolves");
    check(trt_resolve_export("d3dx10_41.dll", "D3DXQuaternionSlerp", 0) != nullptr,
          "d3dx10_41!D3DXQuaternionSlerp resolves");
    check(trt_resolve_export("d3dx10_41.dll", "D3DXFloat16To32Array", 0) != nullptr,
          "d3dx10_41!D3DXFloat16To32Array resolves");
    void* p_opt = trt_resolve_export("d3dx10_41.dll", "D3DXCpuOptimizations", 0);
    check(p_opt != nullptr, "d3dx10_41!D3DXCpuOptimizations resolves");
    if (p_opt) {
      using fn_t = int (TRT_GUEST_ABI*)(int);
      check(reinterpret_cast<fn_t>(p_opt)(1) == 1 && reinterpret_cast<fn_t>(p_opt)(0) == 0,
            "D3DXCpuOptimizations reflects enable flag");
    }
    check(trt_resolve_export("d3dx9_41.dll", "D3DXGeneratePMesh", 0) != nullptr,
          "d3dx9_41!D3DXGeneratePMesh resolves");
    check(trt_resolve_export("d3dx9_41.dll", "D3DXCreatePRTEngine", 0) != nullptr,
          "d3dx9_41!D3DXCreatePRTEngine resolves");
    void* p_dxof = trt_resolve_export("d3dxof.dll", "DirectXFileCreate", 0);
    check(p_dxof != nullptr, "d3dxof!DirectXFileCreate resolves");
    if (p_dxof) {
      using fn_t = i32 (TRT_GUEST_ABI*)(void**);
      void* out = reinterpret_cast<void*>(0x1234);
      i32 hr = reinterpret_cast<fn_t>(p_dxof)(&out);
      check(hr < 0 && out == nullptr, "d3dxof!DirectXFileCreate nulls out-ptr and returns failure HR");
    }
  }

  // 7. mmdevapi.dll ActivateAudioInterfaceAsync / #17 & api-ms-win-rtcore-ntuser-window-l1-1-0.dll
  {
    check(trt_resolve_export("mmdevapi.dll", "ActivateAudioInterfaceAsync", 0) != nullptr,
          "mmdevapi!ActivateAudioInterfaceAsync resolves");
    check(trt_resolve_export("mmdevapi.dll", "#17", 0) != nullptr,
          "mmdevapi!#17 resolves");
    check(trt_resolve_export("api-ms-win-rtcore-ntuser-window-l1-1-0.dll", "GetWindowRect", 0) != nullptr,
          "api-ms-win-rtcore-ntuser-window-l1-1-0 forwards to user32");
  }
}


extern "C" void* trt_pe32_crt_intrinsic(const char* module, const char* symbol);
static void test_sweep4_patterns(void) {
  printf("[test_sweep4_patterns] Micro Platformer msvcrt + Geometry Wars _CI/fpclass/strtod + SetSearchPathMode\n");
  // 1. All 9 Micro Platformer msvcrt.dll exports + _popen + __p__daylight + _mktime64 + strtod + _fpclass
  const char* kMsvcrtSyms[] = {
      "__lconv_init", "_acmdln", "_daylight", "__p__daylight",
      "_pclose", "_wpopen", "_popen",
      "gmtime", "localtime", "mktime", "_mktime64", "time",
      "strtod", "_fpclass",
  };
  for (const char* s : kMsvcrtSyms) {
    check(trt_resolve_export("msvcrt.dll", s, 0) != nullptr, "sweep4: msvcrt export resolves");
  }

  // __lconv_init
  using LconvInitFn = i32 (TRT_GUEST_ABI*)(void);
  auto lconv_init = resolve_fn<LconvInitFn>("msvcrt.dll", "__lconv_init");
  check(lconv_init && lconv_init() == 0, "sweep4: msvcrt!__lconv_init returns 0");

  // _acmdln / _daylight / __p__daylight data exports
  auto* acmdln_ptr = static_cast<char**>(trt_resolve_export("msvcrt.dll", "_acmdln", 0));
  check(acmdln_ptr != nullptr && *acmdln_ptr != nullptr, "sweep4: msvcrt!_acmdln points to non-null cmdline");
  auto* daylight_ptr = static_cast<i32*>(trt_resolve_export("msvcrt.dll", "_daylight", 0));
  using PDaylightFn = i32* (TRT_GUEST_ABI*)(void);
  auto p_daylight = resolve_fn<PDaylightFn>("msvcrt.dll", "__p__daylight");
  check(daylight_ptr != nullptr && p_daylight && p_daylight() == daylight_ptr && *daylight_ptr == 0,
        "sweep4: msvcrt!_daylight and __p__daylight agree");

  // _pclose / _wpopen / _popen
  using PcloseFn = i32 (TRT_GUEST_ABI*)(void*);
  using WpopenFn = void* (TRT_GUEST_ABI*)(const u16*, const u16*);
  using PopenFn = void* (TRT_GUEST_ABI*)(const char*, const char*);
  auto pclose_fn = resolve_fn<PcloseFn>("msvcrt.dll", "_pclose");
  auto wpopen_fn = resolve_fn<WpopenFn>("msvcrt.dll", "_wpopen");
  auto popen_fn = resolve_fn<PopenFn>("msvcrt.dll", "_popen");
  static const u16 kWCmd[] = {'c','m','d',0};
  static const u16 kWMode[] = {'r',0};
  check(pclose_fn && pclose_fn(nullptr) == -1, "sweep4: msvcrt!_pclose returns -1");
  check(wpopen_fn && wpopen_fn(kWCmd, kWMode) == nullptr, "sweep4: msvcrt!_wpopen returns nullptr");
  check(popen_fn && popen_fn("cmd", "r") == nullptr, "sweep4: msvcrt!_popen returns nullptr");

  // time / gmtime / localtime / mktime round-trip
  struct tm32 { i32 sec, min, hour, mday, mon, year, wday, yday, isdst; };
  using TimeFn = i64 (TRT_GUEST_ABI*)(i64*);
  using GmtimeFn = tm32* (TRT_GUEST_ABI*)(const i64*);
  using MktimeFn = i64 (TRT_GUEST_ABI*)(tm32*);
  auto time_fn = resolve_fn<TimeFn>("msvcrt.dll", "time");
  auto gmtime_fn = resolve_fn<GmtimeFn>("msvcrt.dll", "gmtime");
  auto localtime_fn = resolve_fn<GmtimeFn>("msvcrt.dll", "localtime");
  auto mktime_fn = resolve_fn<MktimeFn>("msvcrt.dll", "mktime");
  i64 out_t = 0;
  i64 now = time_fn ? time_fn(&out_t) : 0;
  check(now > 1700000000 && out_t == now, "sweep4: msvcrt!time returns sane epoch and writes out");
  i64 fixed = 1700000000; // 2023-11-14 22:13:20 UTC
  tm32* gtm = gmtime_fn ? gmtime_fn(&fixed) : nullptr;
  check(gtm && gtm->year == 123 && gtm->mon == 10 && gtm->mday == 14 &&
        gtm->hour == 22 && gtm->min == 13 && gtm->sec == 20,
        "sweep4: msvcrt!gmtime decodes 1700000000 accurately");
  tm32* ltm = localtime_fn ? localtime_fn(&fixed) : nullptr;
  check(ltm != nullptr, "sweep4: msvcrt!localtime returns non-null tm");
  tm32 copy = gtm ? *gtm : tm32{};
  i64 rt = mktime_fn ? mktime_fn(&copy) : -1;
  check(rt == fixed, "sweep4: msvcrt!mktime round-trips gmtime result");

  // strtod + _fpclass
  using StrtodFn = double (TRT_GUEST_ABI*)(const char*, char**);
  using FpclassFn = i32 (TRT_GUEST_ABI*)(double);
  auto strtod_fn = resolve_fn<StrtodFn>("msvcrt.dll", "strtod");
  auto fpclass_fn = resolve_fn<FpclassFn>("msvcrt.dll", "_fpclass");
  char* endp = nullptr;
  double d = strtod_fn ? strtod_fn("3.5xyz", &endp) : 0.0;
  check(d == 3.5 && endp && endp[0] == 'x', "sweep4: msvcrt!strtod parses double and sets endp");
  check(fpclass_fn && fpclass_fn(1.5) == 0x0100 && fpclass_fn(-1.5) == 0x0008 &&
        fpclass_fn(0.0) == 0x0040 && fpclass_fn(-0.0) == 0x0020,
        "sweep4: msvcrt!_fpclass classifies normal and signed zero");

  // PE32 CRT intrinsic bindings for msvcrt.dll (_acmdln, _daylight, _CI* math)
  check(trt_pe32_crt_intrinsic("msvcrt.dll", "_acmdln") != nullptr, "sweep4: PE32 intrinsic msvcrt!_acmdln");
  check(trt_pe32_crt_intrinsic("msvcrt.dll", "_daylight") != nullptr, "sweep4: PE32 intrinsic msvcrt!_daylight");
  check(trt_pe32_crt_intrinsic("msvcrt.dll", "_CIcosh") != nullptr, "sweep4: PE32 intrinsic msvcrt!_CIcosh");
  check(trt_pe32_crt_intrinsic("msvcrt.dll", "_CIsinh") != nullptr, "sweep4: PE32 intrinsic msvcrt!_CIsinh");
  check(trt_pe32_crt_intrinsic("msvcrt.dll", "_CItan") != nullptr, "sweep4: PE32 intrinsic msvcrt!_CItan");
  check(trt_pe32_crt_intrinsic("msvcrt.dll", "_CItanh") != nullptr, "sweep4: PE32 intrinsic msvcrt!_CItanh");

  // kernel32!SetSearchPathMode
  using SetSearchPathModeFn = i32 (TRT_GUEST_ABI*)(u32);
  auto sspm = resolve_fn<SetSearchPathModeFn>("kernel32.dll", "SetSearchPathMode");
  check(sspm && sspm(0x00000001u) == 1 && sspm(0x00008001u) == 1 && sspm(0x40000000u) == 0,
        "sweep4: kernel32!SetSearchPathMode validates flags");
}



// run374: LoadKeyboardLayoutA/W (Amazing Spider-Man 8) +
// EnumCalendarInfoW/A (x86 installer 7).
static int g_run374_cal_calls = 0;
static char g_run374_cal_last[128] = {};
static i32 TRT_GUEST_ABI run374_cal_cb_w(u16* s) {
  ++g_run374_cal_calls;
  int i = 0;
  if (s) for (; s[i] && i < 127; ++i) g_run374_cal_last[i] = (char)(u8)s[i];
  g_run374_cal_last[i] = 0;
  return 1;
}
static i32 TRT_GUEST_ABI run374_cal_cb_a(char* s) {
  ++g_run374_cal_calls;
  int i = 0;
  if (s) for (; s[i] && i < 127; ++i) g_run374_cal_last[i] = s[i];
  g_run374_cal_last[i] = 0;
  return 1;
}
static void test_run374_keyboard_calendar(void) {
  printf("[test_run374_keyboard_calendar] LoadKeyboardLayout + EnumCalendarInfo\n");
  using LoadKlAFn = void* (TRT_GUEST_ABI*)(const char*, u32);
  using LoadKlWFn = void* (TRT_GUEST_ABI*)(const u16*, u32);
  using KlNameAFn = i32 (TRT_GUEST_ABI*)(char*);
  auto load_a = resolve_fn<LoadKlAFn>("user32.dll", "LoadKeyboardLayoutA");
  auto load_w = resolve_fn<LoadKlWFn>("user32.dll", "LoadKeyboardLayoutW");
  auto name_a = resolve_fn<KlNameAFn>("user32.dll", "GetKeyboardLayoutNameA");
  check(load_a && (uintptr_t)load_a("00000409", 0) == 0x04090409u,
        "run374: LoadKeyboardLayoutA en-US HKL");
  check(load_a && load_a(nullptr, 0) == nullptr,
        "run374: LoadKeyboardLayoutA null rejected");
  check(load_a && load_a("xyz", 0) == nullptr,
        "run374: LoadKeyboardLayoutA bad KLID rejected");
  static const u16 kDe[] = {'0','0','0','0','0','4','0','7',0};
  check(load_w && (uintptr_t)load_w(kDe, 1u /*KLF_ACTIVATE*/) == 0x04070407u,
        "run374: LoadKeyboardLayoutW de-DE HKL");
  char klid[16] = {};
  check(name_a && name_a(klid) == 1 && strcmp(klid, "00000407") == 0,
        "run374: GetKeyboardLayoutNameA reflects activated layout");
  check(load_a && (uintptr_t)load_a("00010409", 1u) == 0xF0010409u,
        "run374: alternate layout HKL keeps variant");
  check(name_a && name_a(klid) == 1 && strcmp(klid, "00010409") == 0,
        "run374: GetKeyboardLayoutNameA round-trips alternate KLID");
  check(load_a && load_a("00000409", 1u) != nullptr,
        "run374: restore en-US layout");

  using EnumCalFn = i32 (TRT_GUEST_ABI*)(void*, u32, u32, u32);
  auto enum_w = resolve_fn<EnumCalFn>("kernel32.dll", "EnumCalendarInfoW");
  auto enum_a = resolve_fn<EnumCalFn>("kernel32.dll", "EnumCalendarInfoA");
  g_run374_cal_calls = 0; g_run374_cal_last[0] = 0;
  check(enum_w && enum_w((void*)&run374_cal_cb_w, 0x409, 0xFFFFFFFFu, 0x0002u) == 1 &&
        g_run374_cal_calls == 1 && strcmp(g_run374_cal_last, "Gregorian Calendar") == 0,
        "run374: EnumCalendarInfoW CAL_SCALNAME");
  g_run374_cal_calls = 0; g_run374_cal_last[0] = 0;
  check(enum_w && enum_w((void*)&run374_cal_cb_w, 0x409, 1u, 0x0001u) == 1 &&
        g_run374_cal_calls == 1 && strcmp(g_run374_cal_last, "1") == 0,
        "run374: EnumCalendarInfoW CAL_ICALINTVALUE");
  check(enum_w && enum_w(nullptr, 0x409, 1u, 0x0002u) == 0,
        "run374: EnumCalendarInfoW null cb rejected");
  g_run374_cal_calls = 0; g_run374_cal_last[0] = 0;
  check(enum_a && enum_a((void*)&run374_cal_cb_a, 0x409, 1u, 0x0002u) == 1 &&
        g_run374_cal_calls == 1 && strcmp(g_run374_cal_last, "Gregorian Calendar") == 0,
        "run374: EnumCalendarInfoA CAL_SCALNAME");
}

// sweep5: 2026-12-22 queue-diagnosis items 1+3 remainder (Portal 36 /
// Sven 14 / Wallpaper launcher / OpenGL legacy 12 / Quadrillion 22).
extern "C" unsigned int* trt_dstorage_sdk_version_ptr(void);
static i32 TRT_GUEST_ABI sweep5_mf_invoke(void* self, void* result);
static void* g_sweep5_mf_self = nullptr;
static void* g_sweep5_mf_result = nullptr;
static i32 TRT_GUEST_ABI sweep5_mf_invoke(void* self, void* result) {
  g_sweep5_mf_self = self;
  g_sweep5_mf_result = result;
  return 0;
}

static void test_sweep5_api_remainder(void) {
  printf("[test_sweep5_api_remainder] Portal/Sven/Wallpaper/GL/DStorage remainder\n");
  // Must-resolve sweep: Portal os-fallback surface (telemetry union) +
  // Sven console/dlg surface. Regression guard for the whole patterns.
  const struct { const char* mod; const char* sym; } kSweep[] = {
      {"advapi32.dll", "RegCreateKeyExA"}, {"advapi32.dll", "RegEnumKeyExA"},
      {"advapi32.dll", "RegEnumValueA"}, {"advapi32.dll", "RegQueryValueA"},
      {"gdi32.dll", "CopyMetaFileA"}, {"gdi32.dll", "CreateDIBitmap"},
      {"gdi32.dll", "CreateHatchBrush"}, {"gdi32.dll", "DPtoLP"},
      {"gdi32.dll", "Escape"}, {"gdi32.dll", "GetBkColor"},
      {"gdi32.dll", "GetLayout"}, {"gdi32.dll", "GetNearestPaletteIndex"},
      {"gdi32.dll", "GetObjectType"}, {"gdi32.dll", "GetSystemPaletteEntries"},
      {"gdi32.dll", "GetTextColor"}, {"gdi32.dll", "GetViewportExtEx"},
      {"gdi32.dll", "GetWindowExtEx"}, {"gdi32.dll", "OffsetViewportOrgEx"},
      {"gdi32.dll", "OffsetWindowOrgEx"}, {"gdi32.dll", "PtVisible"},
      {"gdi32.dll", "RectVisible"}, {"gdi32.dll", "ScaleViewportExtEx"},
      {"gdi32.dll", "ScaleWindowExtEx"}, {"gdi32.dll", "SetLayout"},
      {"gdi32.dll", "SetROP2"}, {"gdi32.dll", "SetRectRgn"},
      {"gdi32.dll", "SetViewportExtEx"}, {"gdi32.dll", "SetWindowExtEx"},
      {"kernel32.dll", "CopyFileA"}, {"kernel32.dll", "GetFileAttributesExA"},
      {"kernel32.dll", "GetLongPathNameA"},
      {"kernel32.dll", "GetPrivateProfileIntA"},
      {"kernel32.dll", "GetPrivateProfileStringA"},
      {"kernel32.dll", "GetProfileIntA"}, {"kernel32.dll", "GetShortPathNameA"},
      {"kernel32.dll", "GetVolumeInformationA"},
      {"kernel32.dll", "GlobalAddAtomA"}, {"kernel32.dll", "GlobalDeleteAtom"},
      {"kernel32.dll", "GlobalDeleteAtomA"}, {"kernel32.dll", "GlobalFindAtomA"},
      {"kernel32.dll", "GlobalFlags"}, {"kernel32.dll", "GlobalGetAtomNameA"},
      {"kernel32.dll", "GlobalHandle"},
      {"kernel32.dll", "WritePrivateProfileStringA"},
      {"kernel32.dll", "lstrcatA"},
      {"shell32.dll", "DragQueryFileA"}, {"shell32.dll", "SHAppBarMessage"},
      {"shell32.dll", "SHBrowseForFolderA"}, {"shell32.dll", "SHGetDesktopFolder"},
      {"shell32.dll", "SHGetFileInfoA"}, {"shell32.dll", "SHGetPathFromIDListA"},
      {"shell32.dll", "SHGetSpecialFolderLocation"},
      {"shlwapi.dll", "PathFindExtensionA"}, {"shlwapi.dll", "PathIsUNCA"},
      {"shlwapi.dll", "PathStripToRootA"},
      {"user32.dll", "BeginDeferWindowPos"}, {"user32.dll", "CharUpperBuffA"},
      {"user32.dll", "CopyAcceleratorTableA"},
      {"user32.dll", "CreateAcceleratorTableA"},
      {"user32.dll", "CreateDialogIndirectParamA"},
      {"user32.dll", "DefFrameProcA"}, {"user32.dll", "DefMDIChildProcA"},
      {"user32.dll", "DeferWindowPos"}, {"user32.dll", "GetDlgItemInt"},
      {"user32.dll", "LoadStringA"}, {"user32.dll", "SetDlgItemInt"},
      {"user32.dll", "LoadBitmapW"}, {"advapi32.dll", "RegDeleteKeyValueW"},
      // Sven
      {"kernel32.dll", "IsBadReadPtr"}, {"kernel32.dll", "IsBadStringPtrA"},
      {"kernel32.dll", "IsBadWritePtr"},
      {"kernel32.dll", "ReadConsoleOutputCharacterA"},
      {"kernel32.dll", "ReadConsoleOutputCharacterW"},
      {"kernel32.dll", "WriteConsoleOutputAttribute"},
      {"kernel32.dll", "WriteConsoleOutputAttributeA"},
      {"kernel32.dll", "WriteConsoleOutputCharacterA"},
      {"kernel32.dll", "ReadConsoleOutputAttribute"},
      {"kernel32.dll", "WriteConsoleInputA"},
      {"opengl32.dll", "glVertex3i"},
      // Wallpaper remainder + GL uint family + Quadrillion
      {"user32.dll", "SetProcessDefaultLayout"},
      {"user32.dll", "GetProcessDefaultLayout"},
      {"user32.dll", "GetLastActivePopup"},
      {"mfplat.dll", "MFInvokeCallback"},
      {"opengl32.dll", "glUniform1ui"}, {"opengl32.dll", "glUniform2ui"},
      {"opengl32.dll", "glUniform3ui"}, {"opengl32.dll", "glUniform4ui"},
      {"opengl32.dll", "glUniform1uiv"}, {"opengl32.dll", "glUniform2uiv"},
      {"opengl32.dll", "glUniform3uiv"}, {"opengl32.dll", "glUniform4uiv"},
      {"opengl32.dll", "glGetUniformuiv"},
      {"opengl32.dll", "glTexParameterIiv"},
      {"opengl32.dll", "glTexParameterIuiv"},
      {"opengl32.dll", "glGetTexParameterIiv"},
      {"opengl32.dll", "glGetTexParameterIuiv"},
      {"ntdll.dll", "ApiSetQueryApiSetPresence"},
      {"ntdll.dll", "ApiSetQueryApiSetPresenceEx"},
      {"kernelbase.dll", "ApiSetQueryApiSetPresence"},
      {"kernelbase.dll", "ApiSetQueryApiSetPresenceEx"},
  };
  for (const auto& e : kSweep) {
    char lbl[128];
    snprintf(lbl, sizeof(lbl), "sweep5: %s!%s resolves", e.mod, e.sym);
    check(trt_resolve_export(e.mod, e.sym, 0) != nullptr, lbl);
  }
  // x86 arity for the PE32 patterns (Portal/Sven are x86).
  const struct { const char* mod; const char* sym; int n; } kArity[] = {
      {"kernel32.dll", "GlobalDeleteAtomA", 1},
      {"kernel32.dll", "ReadConsoleOutputCharacterA", 5},
      {"kernel32.dll", "WriteConsoleOutputAttributeA", 5},
      {"user32.dll", "GetLastActivePopup", 1},
      {"user32.dll", "SetProcessDefaultLayout", 1},
      {"mfplat.dll", "MFInvokeCallback", 2},
      {"opengl32.dll", "glUniform2ui", 3},
      {"opengl32.dll", "glUniform1uiv", 3},
      {"ntdll.dll", "ApiSetQueryApiSetPresence", 2},
      {"ntdll.dll", "ApiSetQueryApiSetPresenceEx", 3},
  };
  for (const auto& e : kArity) {
    char lbl[128];
    snprintf(lbl, sizeof(lbl), "sweep5: x86 arity %s!%s == %d (got %d)",
             e.mod, e.sym, e.n, trt_abi_arg_count(e.mod, e.sym));
    check(trt_abi_arg_count(e.mod, e.sym) == e.n, lbl);
  }

  // Atom add/delete round-trip via the A alias + bad-atom error.
  {
    using AddAtomFn = u32(TRT_GUEST_ABI*)(const char*);
    using DelAtomFn = u32(TRT_GUEST_ABI*)(u32);
    using FindAtomFn = u32(TRT_GUEST_ABI*)(const char*);
    auto add = resolve_fn<AddAtomFn>("kernel32.dll", "GlobalAddAtomA");
    auto del = resolve_fn<DelAtomFn>("kernel32.dll", "GlobalDeleteAtomA");
    auto find = resolve_fn<FindAtomFn>("kernel32.dll", "GlobalFindAtomA");
    const u32 atom = add ? add("Sweep5Atom") : 0;
    check(atom >= 0xC000 && find && find("sweep5atom") == atom,
          "sweep5: GlobalAddAtomA/FindAtomA round-trip");
    check(del && del(atom) == 0 && find && find("Sweep5Atom") == 0,
          "sweep5: GlobalDeleteAtomA deletes the atom");
    check(del && del(atom) == atom && trt_GetLastError() == 87,
          "sweep5: GlobalDeleteAtomA unknown atom returns atom + ERROR_INVALID_PARAMETER");
  }

  // Console screen buffer: write chars+attrs, read them back, counts exact.
  {
    using GetStdFn = void*(TRT_GUEST_ABI*)(u32);
    using WriteChFn = i32(TRT_GUEST_ABI*)(void*, const char*, u32, u32, u32*);
    using ReadChFn = i32(TRT_GUEST_ABI*)(void*, char*, u32, u32, u32*);
    using WriteAttrFn = i32(TRT_GUEST_ABI*)(void*, const u16*, u32, u32, u32*);
    using ReadAttrFn = i32(TRT_GUEST_ABI*)(void*, u16*, u32, u32, u32*);
    auto get_std = resolve_fn<GetStdFn>("kernel32.dll", "GetStdHandle");
    auto wr_ch = resolve_fn<WriteChFn>("kernel32.dll", "WriteConsoleOutputCharacterA");
    auto rd_ch = resolve_fn<ReadChFn>("kernel32.dll", "ReadConsoleOutputCharacterA");
    auto wr_at = resolve_fn<WriteAttrFn>("kernel32.dll", "WriteConsoleOutputAttributeA");
    auto rd_at = resolve_fn<ReadAttrFn>("kernel32.dll", "ReadConsoleOutputAttribute");
    void* out_h = get_std ? get_std(0xFFFFFFF5u) : nullptr;  // STD_OUTPUT_HANDLE
    const u32 coord = (2u << 16) | 5u;  // x=5, y=2
    u32 n = 0;
    check(out_h && wr_ch && wr_ch(out_h, "SVEN!", 5, coord, &n) == 1 && n == 5,
          "sweep5: WriteConsoleOutputCharacterA writes 5");
    char buf[8] = {};
    n = 0;
    check(rd_ch && rd_ch(out_h, buf, 5, coord, &n) == 1 && n == 5 &&
              memcmp(buf, "SVEN!", 5) == 0,
          "sweep5: ReadConsoleOutputCharacterA reads back written chars");
    const u16 attrs[3] = {0x1F, 0x2E, 0x4C};
    n = 0;
    check(wr_at && wr_at(out_h, attrs, 3, coord, &n) == 1 && n == 3,
          "sweep5: WriteConsoleOutputAttributeA writes 3");
    u16 back[3] = {};
    n = 0;
    check(rd_at && rd_at(out_h, back, 3, coord, &n) == 1 && n == 3 &&
              memcmp(back, attrs, sizeof(attrs)) == 0,
          "sweep5: ReadConsoleOutputAttribute reads back written attrs");
    check(rd_ch && rd_ch(nullptr, buf, 1, coord, &n) == 0 &&
              trt_GetLastError() == 6,
          "sweep5: console read on bad handle is FALSE + ERROR_INVALID_HANDLE");
  }

  // Process default layout round-trip + invalid flag.
  {
    using SetLayoutFn = i32(TRT_GUEST_ABI*)(u32);
    using GetLayoutFn = i32(TRT_GUEST_ABI*)(u32*);
    auto set_l = resolve_fn<SetLayoutFn>("user32.dll", "SetProcessDefaultLayout");
    auto get_l = resolve_fn<GetLayoutFn>("user32.dll", "GetProcessDefaultLayout");
    u32 layout = 0xFFFFFFFFu;
    check(set_l && get_l && set_l(1u) == 1 && get_l(&layout) == 1 && layout == 1u,
          "sweep5: Set/GetProcessDefaultLayout round-trips LAYOUT_RTL");
    check(set_l && set_l(0x80000000u) == 0 && trt_GetLastError() == 87 &&
              get_l(&layout) == 1 && layout == 1u,
          "sweep5: SetProcessDefaultLayout rejects bad flags, keeps old value");
    check(set_l && set_l(0u) == 1, "sweep5: SetProcessDefaultLayout resets to LTR");
  }

  // GetLastActivePopup: self-fallback, owned popup, invalid hwnd.
  {
    using CreateWndFn = void*(TRT_GUEST_ABI*)(u32, const u16*, const u16*, u32,
                                              i32, i32, i32, i32, void*, void*,
                                              void*, void*);
    using PopupFn = void*(TRT_GUEST_ABI*)(void*);
    auto create_wnd = resolve_fn<CreateWndFn>("user32.dll", "CreateWindowExW");
    auto popup = resolve_fn<PopupFn>("user32.dll", "GetLastActivePopup");
    static const u16 k_cls[] = {'S', 'T', 'A', 'T', 'I', 'C', 0};
    static const u16 k_title[] = {'S', '5', 0};
    void* owner = create_wnd ? create_wnd(0, k_cls, k_title, 0x00CF0000u, 0, 0,
                                          100, 100, nullptr, nullptr, nullptr,
                                          nullptr)
                             : nullptr;
    check(owner != nullptr, "sweep5: owner window created");
    if (owner && popup) {
      check(popup(owner) == owner,
            "sweep5: GetLastActivePopup falls back to the window itself");
      void* owned = create_wnd(0, k_cls, k_title, 0x80000000u, 0, 0, 50, 50,
                               owner, nullptr, nullptr, nullptr);
      check(owned && popup(owner) == owned,
            "sweep5: GetLastActivePopup returns the owned popup");
    }
    check(popup && popup(nullptr) == nullptr && trt_GetLastError() == 1400,
          "sweep5: GetLastActivePopup(NULL) is NULL + ERROR_INVALID_WINDOW_HANDLE");
  }

  // MFInvokeCallback actually invokes with the async result (state carrier).
  {
    using InvokeFn = i32(TRT_GUEST_ABI*)(void*, void*);
    using CreateArFn = i32(TRT_GUEST_ABI*)(void*, void*, void*, void**);
    auto invoke = resolve_fn<InvokeFn>("mfplat.dll", "MFInvokeCallback");
    auto create_ar = resolve_fn<CreateArFn>("mfplat.dll", "MFCreateAsyncResult");
    static void* vt[5] = {};
    vt[4] = (void*)&sweep5_mf_invoke;
    static void* cb_vtbl = (void*)vt;  // COM object: first field is vtbl ptr
    void* cb_obj = (void*)&cb_vtbl;
    void* state_sentinel = (void*)(uintptr_t)0x5EED;
    void* ar = nullptr;
    const i32 ar_hr = create_ar ? create_ar(nullptr, cb_obj, nullptr, &ar) : -1;
    check(ar_hr == 0 && ar != nullptr, "sweep5: MFCreateAsyncResult for invoke test");
    g_sweep5_mf_self = nullptr;
    g_sweep5_mf_result = nullptr;
    check(invoke && invoke(cb_obj, ar) == 0 && g_sweep5_mf_self == cb_obj &&
              g_sweep5_mf_result == ar,
          "sweep5: MFInvokeCallback invokes callback with the async result");
    check(invoke && invoke(nullptr, ar) == (i32)0x80004003u,
          "sweep5: MFInvokeCallback(NULL) is E_POINTER");
    (void)state_sentinel;
  }

  // ApiSet presence from the loader's own contract table.
  {
    struct unicode_string { u16 length; u16 max_length; u32 pad; const u16* buf; };
    using PresenceFn = i32(TRT_GUEST_ABI*)(const void*, u8*);
    using PresenceExFn = i32(TRT_GUEST_ABI*)(const void*, u8*, u8*);
    auto presence = resolve_fn<PresenceFn>("ntdll.dll", "ApiSetQueryApiSetPresence");
    auto presence_ex = resolve_fn<PresenceExFn>("ntdll.dll", "ApiSetQueryApiSetPresenceEx");
    static const u16 k_known[] = {'a','p','i','-','m','s','-','w','i','n','-',
        'c','o','r','e','-','s','y','n','c','h','-','l','1','-','2','-','0',0};
    static const u16 k_unknown[] = {'a','p','i','-','m','s','-','w','i','n','-',
        'c','o','r','e','-','n','o','p','e','-','l','1','-','0','-','0',0};
    unicode_string known{(u16)(sizeof(k_known) - 2), (u16)sizeof(k_known), 0, k_known};
    unicode_string unknown{(u16)(sizeof(k_unknown) - 2), (u16)sizeof(k_unknown), 0, k_unknown};
    u8 present = 0xEE, sealed = 0xEE;
    const i32 pres_status = presence ? presence(&known, &present) : -1;
    char pres_lbl[128];
    snprintf(pres_lbl, sizeof(pres_lbl),
             "sweep5: ApiSetQueryApiSetPresence known contract present "
             "(status=0x%x present=%u len=%u)",
             (u32)pres_status, present, known.length);
    check(pres_status == 0 && present == 1, pres_lbl);
    present = 0xEE;
    check(presence_ex && presence_ex(&unknown, &present, &sealed) == 0 &&
              present == 0 && sealed == 0,
          "sweep5: ApiSetQueryApiSetPresenceEx unknown contract is absent");
    check(presence && presence(nullptr, &present) == (i32)0xC000000Du,
          "sweep5: ApiSetQueryApiSetPresence(NULL) is STATUS_INVALID_PARAMETER");
  }

  // DStorageSDKVersion synthesis: version variable + non-exe still fails.
  {
    unsigned int* ver = trt_dstorage_sdk_version_ptr();
    check(ver && *ver == 123u,
          "sweep5: DStorageSDKVersion bridge variable holds 1.2.3 (123)");
    using GpaFn = void*(TRT_GUEST_ABI*)(void*, const char*);
    using GmhFn = void*(TRT_GUEST_ABI*)(const char*);
    auto gpa = resolve_fn<GpaFn>("kernel32.dll", "GetProcAddress");
    auto gmh = resolve_fn<GmhFn>("kernel32.dll", "GetModuleHandleA");
    void* hk32 = gmh ? gmh("kernel32.dll") : nullptr;
    check(gpa && hk32 && gpa(hk32, "DStorageSDKVersion") == nullptr,
          "sweep5: GPA(DStorageSDKVersion) on non-exe module still NULL");
    if (trt_image* main_img = trt_images_first()) {
      void* hmain = trt_images_handle(main_img);
      void* got = (gpa && hmain) ? gpa(hmain, "DStorageSDKVersion") : nullptr;
      check(got == (void*)ver,
            "sweep5: GPA(main exe, DStorageSDKVersion) synthesizes version");
    }
  }

  // GL uint uniforms set/get round-trip on a real program.
  {
    using WglCreateFn = void*(TRT_GUEST_ABI*)(void*);
    using WglMakeFn = i32(TRT_GUEST_ABI*)(void*, void*);
    using CreateShaderFn = u32(TRT_GUEST_ABI*)(u32);
    using ShaderSrcFn = void(TRT_GUEST_ABI*)(u32, i32, const char* const*, const i32*);
    using VoidUFn = void(TRT_GUEST_ABI*)(u32);
    using CreateProgFn = u32(TRT_GUEST_ABI*)(void);
    using AttachFn = void(TRT_GUEST_ABI*)(u32, u32);
    using GetLocFn = i32(TRT_GUEST_ABI*)(u32, const char*);
    using Uniform2uiFn = void(TRT_GUEST_ABI*)(i32, u32, u32);
    using Uniform1uivFn = void(TRT_GUEST_ABI*)(i32, i32, const u32*);
    using GetUniformuivFn = void(TRT_GUEST_ABI*)(u32, i32, u32*);
    auto wgl_create = resolve_fn<WglCreateFn>("opengl32.dll", "wglCreateContext");
    auto wgl_make = resolve_fn<WglMakeFn>("opengl32.dll", "wglMakeCurrent");
    void* ctx = wgl_create ? wgl_create(nullptr) : nullptr;
    if (ctx && wgl_make) wgl_make(nullptr, ctx);
    auto cr_sh = resolve_fn<CreateShaderFn>("opengl32.dll", "glCreateShader");
    auto sh_src = resolve_fn<ShaderSrcFn>("opengl32.dll", "glShaderSource");
    auto cmp_sh = resolve_fn<VoidUFn>("opengl32.dll", "glCompileShader");
    auto mk_prog = resolve_fn<CreateProgFn>("opengl32.dll", "glCreateProgram");
    auto attach = resolve_fn<AttachFn>("opengl32.dll", "glAttachShader");
    auto link = resolve_fn<VoidUFn>("opengl32.dll", "glLinkProgram");
    auto use = resolve_fn<VoidUFn>("opengl32.dll", "glUseProgram");
    auto get_loc = resolve_fn<GetLocFn>("opengl32.dll", "glGetUniformLocation");
    auto uni2ui = resolve_fn<Uniform2uiFn>("opengl32.dll", "glUniform2ui");
    auto uni1uiv = resolve_fn<Uniform1uivFn>("opengl32.dll", "glUniform1uiv");
    auto get_uiv = resolve_fn<GetUniformuivFn>("opengl32.dll", "glGetUniformuiv");
    check(ctx && cr_sh && mk_prog && uni2ui && get_uiv,
          "sweep5: GL context + uint uniform procs resolve");
    if (ctx && cr_sh && sh_src && cmp_sh && mk_prog && attach && link && use &&
        get_loc && uni2ui && uni1uiv && get_uiv) {
      const char* vs_src =
          "#version 330\n"
          "uniform uvec2 u_pair;\n"
          "uniform uint u_count;\n"
          "void main() { gl_Position = vec4(float(u_pair.x) + float(u_count)); }\n";
      const char* fs_src =
          "#version 330\n"
          "out vec4 c;\n"
          "void main() { c = vec4(1.0); }\n";
      u32 vs = cr_sh(0x8B31u);
      const char* vs_arr[1] = {vs_src};
      sh_src(vs, 1, vs_arr, nullptr);
      cmp_sh(vs);
      u32 fs = cr_sh(0x8B30u);
      const char* fs_arr[1] = {fs_src};
      sh_src(fs, 1, fs_arr, nullptr);
      cmp_sh(fs);
      u32 prog = mk_prog();
      attach(prog, vs);
      attach(prog, fs);
      link(prog);
      use(prog);
      const i32 loc_pair = get_loc(prog, "u_pair");
      const i32 loc_count = get_loc(prog, "u_count");
      check(loc_pair >= 0 && loc_count >= 0,
            "sweep5: uint uniform locations resolve");
      if (loc_pair >= 0 && loc_count >= 0) {
        uni2ui(loc_pair, 4000000000u, 7u);
        const u32 cnt[1] = {123456u};
        uni1uiv(loc_count, 1, cnt);
        u32 pair_back[2] = {};
        u32 count_back = 0;
        get_uiv(prog, loc_pair, pair_back);
        get_uiv(prog, loc_count, &count_back);
        check(pair_back[0] == 4000000000u && pair_back[1] == 7u &&
                  count_back == 123456u,
              "sweep5: glUniform2ui/1uiv round-trip through glGetUniformuiv");
      }
      // TexParameterI border color round-trip.
      using TexParamIFn = void(TRT_GUEST_ABI*)(u32, u32, const i32*);
      using GetTexParamIFn = void(TRT_GUEST_ABI*)(u32, u32, i32*);
      auto tex_i = resolve_fn<TexParamIFn>("opengl32.dll", "glTexParameterIiv");
      auto get_tex_i = resolve_fn<GetTexParamIFn>("opengl32.dll", "glGetTexParameterIiv");
      const i32 border[4] = {11, 22, 33, 44};
      i32 border_back[4] = {};
      if (tex_i && get_tex_i) {
        tex_i(0x0DE1u, 0x1004u, border);  // GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR
        get_tex_i(0x0DE1u, 0x1004u, border_back);
      }
      check(memcmp(border, border_back, sizeof(border)) == 0,
            "sweep5: glTexParameterIiv border color round-trips");
    }
  }
}

static void test_run409_webfishing_and_worms_surface() {
  // run409: WEBFISHING (144 legacy GL + 8 FBO-EXT) & Worms Crazy Golf (MSVCP80/MSVCR80/USER32) + os-fallback.
  struct Entry { const char* mod; const char* sym; };
  static const Entry k_entries[] = {
      {"opengl32.dll", "glBitmap"},
      {"opengl32.dll", "glBlitFramebufferEXT"},
      {"opengl32.dll", "glClearAccum"},
      {"opengl32.dll", "glClearIndex"},
      {"opengl32.dll", "glClipPlane"},
      {"opengl32.dll", "glColor3b"},
      {"opengl32.dll", "glColor3bv"},
      {"opengl32.dll", "glColor3d"},
      {"opengl32.dll", "glColor3dv"},
      {"opengl32.dll", "glColor3i"},
      {"opengl32.dll", "glColor3iv"},
      {"opengl32.dll", "glColor3s"},
      {"opengl32.dll", "glColor3sv"},
      {"opengl32.dll", "glColor3ubv"},
      {"opengl32.dll", "glColor3ui"},
      {"opengl32.dll", "glColor3uiv"},
      {"opengl32.dll", "glColor3us"},
      {"opengl32.dll", "glColor3usv"},
      {"opengl32.dll", "glColor4b"},
      {"opengl32.dll", "glColor4bv"},
      {"opengl32.dll", "glColor4d"},
      {"opengl32.dll", "glColor4dv"},
      {"opengl32.dll", "glColor4i"},
      {"opengl32.dll", "glColor4iv"},
      {"opengl32.dll", "glColor4s"},
      {"opengl32.dll", "glColor4sv"},
      {"opengl32.dll", "glColor4ui"},
      {"opengl32.dll", "glColor4uiv"},
      {"opengl32.dll", "glColor4us"},
      {"opengl32.dll", "glColor4usv"},
      {"opengl32.dll", "glDeleteRenderbuffersEXT"},
      {"opengl32.dll", "glEdgeFlag"},
      {"opengl32.dll", "glEdgeFlagv"},
      {"opengl32.dll", "glFeedbackBuffer"},
      {"opengl32.dll", "glFogiv"},
      {"opengl32.dll", "glFramebufferTexture1DEXT"},
      {"opengl32.dll", "glFramebufferTexture3DEXT"},
      {"opengl32.dll", "glFramebufferTextureLayer"},
      {"opengl32.dll", "glGetRenderbufferParameterivEXT"},
      {"opengl32.dll", "glGetTexLevelParameterfv"},
      {"opengl32.dll", "glGetTexParameterfv"},
      {"opengl32.dll", "glIndexMask"},
      {"opengl32.dll", "glIndexd"},
      {"opengl32.dll", "glIndexdv"},
      {"opengl32.dll", "glIndexf"},
      {"opengl32.dll", "glIndexfv"},
      {"opengl32.dll", "glIndexi"},
      {"opengl32.dll", "glIndexiv"},
      {"opengl32.dll", "glIndexs"},
      {"opengl32.dll", "glIndexsv"},
      {"opengl32.dll", "glInitNames"},
      {"opengl32.dll", "glIsFramebufferEXT"},
      {"opengl32.dll", "glIsRenderbufferEXT"},
      {"opengl32.dll", "glLightModeliv"},
      {"opengl32.dll", "glLighti"},
      {"opengl32.dll", "glLightiv"},
      {"opengl32.dll", "glLineStipple"},
      {"opengl32.dll", "glLoadName"},
      {"opengl32.dll", "glLogicOp"},
      {"opengl32.dll", "glMateriali"},
      {"opengl32.dll", "glMaterialiv"},
      {"opengl32.dll", "glNormal3b"},
      {"opengl32.dll", "glNormal3bv"},
      {"opengl32.dll", "glNormal3d"},
      {"opengl32.dll", "glNormal3dv"},
      {"opengl32.dll", "glNormal3i"},
      {"opengl32.dll", "glNormal3iv"},
      {"opengl32.dll", "glNormal3s"},
      {"opengl32.dll", "glNormal3sv"},
      {"opengl32.dll", "glPassThrough"},
      {"opengl32.dll", "glPolygonStipple"},
      {"opengl32.dll", "glPopName"},
      {"opengl32.dll", "glPushName"},
      {"opengl32.dll", "glRasterPos2d"},
      {"opengl32.dll", "glRasterPos2dv"},
      {"opengl32.dll", "glRasterPos2f"},
      {"opengl32.dll", "glRasterPos2fv"},
      {"opengl32.dll", "glRasterPos2i"},
      {"opengl32.dll", "glRasterPos2iv"},
      {"opengl32.dll", "glRasterPos2s"},
      {"opengl32.dll", "glRasterPos2sv"},
      {"opengl32.dll", "glRasterPos3d"},
      {"opengl32.dll", "glRasterPos3dv"},
      {"opengl32.dll", "glRasterPos3f"},
      {"opengl32.dll", "glRasterPos3fv"},
      {"opengl32.dll", "glRasterPos3i"},
      {"opengl32.dll", "glRasterPos3iv"},
      {"opengl32.dll", "glRasterPos3s"},
      {"opengl32.dll", "glRasterPos3sv"},
      {"opengl32.dll", "glRasterPos4d"},
      {"opengl32.dll", "glRasterPos4dv"},
      {"opengl32.dll", "glRasterPos4f"},
      {"opengl32.dll", "glRasterPos4fv"},
      {"opengl32.dll", "glRasterPos4i"},
      {"opengl32.dll", "glRasterPos4iv"},
      {"opengl32.dll", "glRasterPos4s"},
      {"opengl32.dll", "glRasterPos4sv"},
      {"opengl32.dll", "glRectd"},
      {"opengl32.dll", "glRectdv"},
      {"opengl32.dll", "glRectf"},
      {"opengl32.dll", "glRectfv"},
      {"opengl32.dll", "glRecti"},
      {"opengl32.dll", "glRectiv"},
      {"opengl32.dll", "glRects"},
      {"opengl32.dll", "glRectsv"},
      {"opengl32.dll", "glRenderMode"},
      {"opengl32.dll", "glSelectBuffer"},
      {"opengl32.dll", "glTexCoord1d"},
      {"opengl32.dll", "glTexCoord1dv"},
      {"opengl32.dll", "glTexCoord1f"},
      {"opengl32.dll", "glTexCoord1fv"},
      {"opengl32.dll", "glTexCoord1i"},
      {"opengl32.dll", "glTexCoord1iv"},
      {"opengl32.dll", "glTexCoord1s"},
      {"opengl32.dll", "glTexCoord1sv"},
      {"opengl32.dll", "glTexCoord2dv"},
      {"opengl32.dll", "glTexCoord2i"},
      {"opengl32.dll", "glTexCoord2iv"},
      {"opengl32.dll", "glTexCoord2s"},
      {"opengl32.dll", "glTexCoord2sv"},
      {"opengl32.dll", "glTexCoord3d"},
      {"opengl32.dll", "glTexCoord3dv"},
      {"opengl32.dll", "glTexCoord3f"},
      {"opengl32.dll", "glTexCoord3fv"},
      {"opengl32.dll", "glTexCoord4d"},
      {"opengl32.dll", "glTexCoord4dv"},
      {"opengl32.dll", "glTexCoord4f"},
      {"opengl32.dll", "glTexCoord4fv"},
      {"opengl32.dll", "glTexCoord4i"},
      {"opengl32.dll", "glTexCoord4iv"},
      {"opengl32.dll", "glTexCoord4s"},
      {"opengl32.dll", "glTexCoord4sv"},
      {"opengl32.dll", "glTexEnviv"},
      {"opengl32.dll", "glTexGend"},
      {"opengl32.dll", "glTexGendv"},
      {"opengl32.dll", "glTexGenf"},
      {"opengl32.dll", "glTexGeniv"},
      {"opengl32.dll", "glVertex2dv"},
      {"opengl32.dll", "glVertex2iv"},
      {"opengl32.dll", "glVertex2s"},
      {"opengl32.dll", "glVertex2sv"},
      {"opengl32.dll", "glVertex3dv"},
      {"opengl32.dll", "glVertex3i"},
      {"opengl32.dll", "glVertex3iv"},
      {"opengl32.dll", "glVertex3s"},
      {"opengl32.dll", "glVertex3sv"},
      {"opengl32.dll", "glVertex4d"},
      {"opengl32.dll", "glVertex4dv"},
      {"opengl32.dll", "glVertex4i"},
      {"opengl32.dll", "glVertex4iv"},
      {"opengl32.dll", "glVertex4s"},
      {"opengl32.dll", "glVertex4sv"},
      {"MSVCP80.dll", "??0?$allocator@D@std@@QAE@ABV01@@Z"},
      {"MSVCP80.dll", "??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@ABV01@@Z"},
      {"MSVCP80.dll", "??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@PBD@Z"},
      {"MSVCP80.dll", "??1?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@XZ"},
      {"MSVCP80.dll", "?allocate@?$allocator@D@std@@QAEPADI@Z"},
      {"MSVCP80.dll", "?c_str@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEPBDXZ"},
      {"MSVCP80.dll", "?deallocate@?$allocator@D@std@@QAEXPADI@Z"},
      {"MSVCP80.dll", "?max_size@?$allocator@D@std@@QBEIXZ"},
      {"MSVCR80.dll", "?_set_se_translator@@YAP6AXIPAU_EXCEPTION_POINTERS@@@ZP6AXI0@Z@Z"},
      {"MSVCR80.dll", "?terminate@@YAXXZ"},
      {"MSVCR80.dll", "_CIacos"},
      {"MSVCR80.dll", "_CIcos"},
      {"MSVCR80.dll", "_CIsin"},
      {"MSVCR80.dll", "_CIsqrt"},
      {"MSVCR80.dll", "__dllonexit"},
      {"MSVCR80.dll", "__iob_func"},
      {"MSVCR80.dll", "_amsg_exit"},
      {"MSVCR80.dll", "_decode_pointer"},
      {"MSVCR80.dll", "_filelength"},
      {"MSVCR80.dll", "_fileno"},
      {"MSVCR80.dll", "_gmtime64"},
      {"MSVCR80.dll", "_heapchk"},
      {"MSVCR80.dll", "_itoa"},
      {"MSVCR80.dll", "_localtime64"},
      {"MSVCR80.dll", "_lock"},
      {"MSVCR80.dll", "_ltoa"},
      {"MSVCR80.dll", "_mkdir"},
      {"MSVCR80.dll", "_onexit"},
      {"MSVCR80.dll", "_snprintf"},
      {"MSVCR80.dll", "_stat64i32"},
      {"MSVCR80.dll", "_stricmp"},
      {"MSVCR80.dll", "_strtoui64"},
      {"MSVCR80.dll", "_time64"},
      {"MSVCR80.dll", "_unlock"},
      {"MSVCR80.dll", "_vsnprintf"},
      {"MSVCR80.dll", "_wassert"},
      {"MSVCR80.dll", "abort"},
      {"MSVCR80.dll", "abs"},
      {"MSVCR80.dll", "acos"},
      {"MSVCR80.dll", "asctime"},
      {"MSVCR80.dll", "atan"},
      {"MSVCR80.dll", "atoi"},
      {"MSVCR80.dll", "bsearch"},
      {"MSVCR80.dll", "clock"},
      {"MSVCR80.dll", "exit"},
      {"MSVCR80.dll", "fclose"},
      {"MSVCR80.dll", "feof"},
      {"MSVCR80.dll", "fflush"},
      {"MSVCR80.dll", "fmod"},
      {"MSVCR80.dll", "fopen"},
      {"MSVCR80.dll", "fprintf"},
      {"MSVCR80.dll", "fread"},
      {"MSVCR80.dll", "fseek"},
      {"MSVCR80.dll", "ftell"},
      {"MSVCR80.dll", "fwrite"},
      {"MSVCR80.dll", "labs"},
      {"MSVCR80.dll", "localeconv"},
      {"MSVCR80.dll", "memchr"},
      {"MSVCR80.dll", "memmove"},
      {"MSVCR80.dll", "memmove_s"},
      {"MSVCR80.dll", "qsort"},
      {"MSVCR80.dll", "rand"},
      {"MSVCR80.dll", "srand"},
      {"MSVCR80.dll", "strcspn"},
      {"MSVCR80.dll", "strstr"},
      {"MSVCR80.dll", "strtoul"},
      {"MSVCR80.dll", "tan"},
      {"MSVCR80.dll", "tolower"},
      {"MSVCR80.dll", "toupper"},
      {"MSVCR80.dll", "vfprintf"},
      {"MSVCR80.dll", "vsprintf"},
      {"USER32.dll", "SwapMouseButton"},
      {"WINMM.dll", "midiInGetID"},
      {"USER32.dll", "CloseWindow"},
  };
  for (const auto& e : k_entries) {
    check(trt_resolve_module(nullptr, e.mod, e.sym, 0) != nullptr, e.sym);
  }
}

static void test_wine_crt_posix_msix_lane3() {
  // 1. POSIX File I/O (VFS/MSIX routed)
  {
    using SopenS = i32 (TRT_GUEST_ABI*)(i32*, const char*, i32, i32, i32);
    using WsopenS = i32 (TRT_GUEST_ABI*)(i32*, const u16*, i32, i32, i32);
    using WriteFn = i32 (TRT_GUEST_ABI*)(i32, const void*, u32);
    using ReadFn = i32 (TRT_GUEST_ABI*)(i32, void*, u32);
    using LseekFn = i32 (TRT_GUEST_ABI*)(i32, i32, i32);
    using CloseFn = i32 (TRT_GUEST_ABI*)(i32);
    using TellFn = i32 (TRT_GUEST_ABI*)(i32);
    using EofFn = i32 (TRT_GUEST_ABI*)(i32);
    using CommitFn = i32 (TRT_GUEST_ABI*)(i32);
    using ChsizeS = i32 (TRT_GUEST_ABI*)(i32, i64);
    using LockFn = i32 (TRT_GUEST_ABI*)(i32, i32, i32);
    using Dup2Fn = i32 (TRT_GUEST_ABI*)(i32, i32);
    using PipeFn = i32 (TRT_GUEST_ABI*)(i32*, u32, i32);
    using UmaskFn = i32 (TRT_GUEST_ABI*)(i32);
    using UmaskSFn = i32 (TRT_GUEST_ABI*)(i32, i32*);
    using AccessSFn = i32 (TRT_GUEST_ABI*)(const char*, i32);
    using UnlinkFn = i32 (TRT_GUEST_ABI*)(const char*);
    using GetDriveFn = i32 (TRT_GUEST_ABI*)(void);
    using ChDriveFn = i32 (TRT_GUEST_ABI*)(i32);
    using GetDrivesFn = u32 (TRT_GUEST_ABI*)(void);
    using SplitPathS = i32 (TRT_GUEST_ABI*)(const char*, char*, u64, char*, u64, char*, u64, char*, u64);
    using MakepathFn = void (TRT_GUEST_ABI*)(char*, const char*, const char*, const char*, const char*);
    using MktempSFn = i32 (TRT_GUEST_ABI*)(char*, u64);
    using PopenFn = void* (TRT_GUEST_ABI*)(const char*, const char*);
    using PcloseFn = i32 (TRT_GUEST_ABI*)(void*);

    auto sopen_s = resolve_fn<SopenS>("msvcrt.dll", "_sopen_s");
    auto wsopen_s = resolve_fn<WsopenS>("msvcrt.dll", "_wsopen_s");
    auto wr = resolve_fn<WriteFn>("msvcrt.dll", "_write");
    auto rd = resolve_fn<ReadFn>("msvcrt.dll", "_read");
    auto lseek_fn = resolve_fn<LseekFn>("msvcrt.dll", "_lseek");
    auto cl = resolve_fn<CloseFn>("msvcrt.dll", "_close");
    auto tell = resolve_fn<TellFn>("msvcrt.dll", "_tell");
    auto eof = resolve_fn<EofFn>("msvcrt.dll", "_eof");
    auto commit = resolve_fn<CommitFn>("msvcrt.dll", "_commit");
    auto chsize_s = resolve_fn<ChsizeS>("msvcrt.dll", "_chsize_s");
    auto locking = resolve_fn<LockFn>("msvcrt.dll", "_locking");
    auto dup2_fn = resolve_fn<Dup2Fn>("msvcrt.dll", "_dup2");
    auto pipe_fn = resolve_fn<PipeFn>("msvcrt.dll", "_pipe");
    auto umask_fn = resolve_fn<UmaskFn>("msvcrt.dll", "_umask");
    auto umask_s = resolve_fn<UmaskSFn>("msvcrt.dll", "_umask_s");
    auto access_s = resolve_fn<AccessSFn>("msvcrt.dll", "_access_s");
    auto unlink_fn = resolve_fn<UnlinkFn>("msvcrt.dll", "unlink");
    auto getdrive = resolve_fn<GetDriveFn>("msvcrt.dll", "_getdrive");
    auto chdrive = resolve_fn<ChDriveFn>("msvcrt.dll", "_chdrive");
    auto getdrives = resolve_fn<GetDrivesFn>("msvcrt.dll", "_getdrives");
    auto splitpath_s = resolve_fn<SplitPathS>("msvcrt.dll", "_splitpath_s");
    auto makepath = resolve_fn<MakepathFn>("msvcrt.dll", "_makepath");
    auto mktemp_s = resolve_fn<MktempSFn>("msvcrt.dll", "_mktemp_s");
    auto popen_fn = resolve_fn<PopenFn>("msvcrt.dll", "_popen");
    auto pclose_fn = resolve_fn<PcloseFn>("msvcrt.dll", "_pclose");

    check(sopen_s && wsopen_s && wr && rd && lseek_fn && cl && tell && eof &&
          commit && chsize_s && locking && dup2_fn && pipe_fn && umask_fn &&
          umask_s && access_s && unlink_fn && getdrive && chdrive && getdrives &&
          splitpath_s && makepath && mktemp_s && popen_fn && pclose_fn,
          "lane3: POSIX file I/O exports resolve");

    const char* tmp_path = "/tmp/tiramisu_lane3_crt_test.bin";
    i32 fd = -1;
    check(sopen_s(&fd, tmp_path, 0x0002 | 0x0100 | 0x0200 | 0x8000, 0x40, 0x0180) == 0 && fd >= 3,
          "lane3: _sopen_s creates file");
    check(wr(fd, "hello_msix", 10) == 10 && tell(fd) == 10 && eof(fd) == 1,
          "lane3: _write/_tell/_eof at end");
    check(commit(fd) == 0 && locking(fd, 2, 4) == 0 && locking(fd, 0, 4) == 0,
          "lane3: _commit & _locking succeed");
    check(chsize_s(fd, 5) == 0 && lseek_fn(fd, 0, 0) == 0 && eof(fd) == 0,
          "lane3: _chsize_s truncates & _eof=0 at start");
    char rbuf[16] = {0};
    check(rd(fd, rbuf, 10) == 5 && memcmp(rbuf, "hello", 5) == 0, "lane3: _read truncated data");
    check(dup2_fn(fd, fd + 1) == 0 && cl(fd + 1) == 0 && cl(fd) == 0, "lane3: _dup2 & _close");
    check(access_s(tmp_path, 0) == 0 && unlink_fn(tmp_path) == 0 && access_s(tmp_path, 0) != 0,
          "lane3: _access_s & unlink");

    i32 pfds[2] = {-1, -1};
    check(pipe_fn(pfds, 4096, 0x8000) == 0 && pfds[0] >= 3 && pfds[1] >= 3, "lane3: _pipe creates pair");
    char pbuf[8] = {0};
    check(wr(pfds[1], "PIPE", 4) == 4 && rd(pfds[0], pbuf, 4) == 4 && memcmp(pbuf, "PIPE", 4) == 0,
          "lane3: _pipe write/read round-trip");
    cl(pfds[0]); cl(pfds[1]);

    i32 old_u = -1;
    check(umask_s(0x0080, &old_u) == 0 && umask_fn(0) == 0x0080, "lane3: _umask/_umask_s");
    check(getdrive() == 3 && (getdrives() & (1u << 2)) != 0 && chdrive(4) == 0 && getdrive() == 4 && chdrive(3) == 0,
          "lane3: _getdrive/_chdrive/_getdrives");

    char drv[8], dir[64], fn[64], ext[16], full[128];
    check(splitpath_s("C:\\games\\hero.exe", drv, sizeof(drv), dir, sizeof(dir), fn, sizeof(fn), ext, sizeof(ext)) == 0 &&
          strcmp(drv, "C:") == 0 && strcmp(dir, "\\games\\") == 0 && strcmp(fn, "hero") == 0 && strcmp(ext, ".exe") == 0,
          "lane3: _splitpath_s");
    makepath(full, "C", "\\games", "hero", "exe");
    check(strcmp(full, "C:\\games\\hero.exe") == 0, "lane3: _makepath");

    char tmpl[32] = "tmpXXXXXX";
    check(mktemp_s(tmpl, sizeof(tmpl)) == 0 && strcmp(tmpl, "tmpXXXXXX") != 0, "lane3: _mktemp_s");
    check(popen_fn("cmd", "r") == nullptr && pclose_fn(nullptr) == -1, "lane3: _popen/_pclose MSIX fallback");
  }

  // 2. Time & Locale-aware Time
  {
    struct TestTm { i32 sec, min, hour, mday, mon, year, wday, yday, isdst; };
    using Localtime64S = i32 (TRT_GUEST_ABI*)(TestTm*, const i64*);
    using Gmtime64S = i32 (TRT_GUEST_ABI*)(TestTm*, const i64*);
    using Mkgmtime64 = i64 (TRT_GUEST_ABI*)(TestTm*);
    using DifftimeFn = double (TRT_GUEST_ABI*)(i64, i64);
    using StrftimeL = u64 (TRT_GUEST_ABI*)(char*, u64, const char*, const TestTm*, void*);
    using TimespecGet = i32 (TRT_GUEST_ABI*)(void*, i32);
    using GetTzFn = i32 (TRT_GUEST_ABI*)(i32*);

    auto lt_s = resolve_fn<Localtime64S>("msvcrt.dll", "_localtime64_s");
    auto gm_s = resolve_fn<Gmtime64S>("msvcrt.dll", "_gmtime64_s");
    auto mkgm = resolve_fn<Mkgmtime64>("msvcrt.dll", "_mkgmtime64");
    auto diff = resolve_fn<DifftimeFn>("msvcrt.dll", "difftime");
    auto strf_l = resolve_fn<StrftimeL>("msvcrt.dll", "_strftime_l");
    auto ts_get = resolve_fn<TimespecGet>("msvcrt.dll", "timespec_get");
    auto get_tz = resolve_fn<GetTzFn>("msvcrt.dll", "_get_timezone");

    check(lt_s && gm_s && mkgm && diff && strf_l && ts_get && get_tz, "lane3: time exports resolve");
    i64 epoch = 1700000000LL;
    TestTm gmt{};
    check(gm_s(&gmt, &epoch) == 0 && mkgm(&gmt) == epoch, "lane3: _gmtime64_s / _mkgmtime64 round-trip");
    TestTm loc{};
    check(lt_s(&loc, &epoch) == 0 && diff(100, 40) == 60.0, "lane3: _localtime64_s / difftime");
    char tbuf[64] = {0};
    check(strf_l(tbuf, sizeof(tbuf), "%Y-%m-%d", &gmt, nullptr) == 10 && strcmp(tbuf, "2023-11-14") == 0,
          "lane3: _strftime_l");
    struct { i64 s; i32 ns; i32 pad; } ts{};
    check(ts_get(&ts, 1) == 1 && ts.s > 1700000000LL, "lane3: timespec_get");
    i32 tz = -1;
    check(get_tz(&tz) == 0 && tz == 0, "lane3: _get_timezone");
  }

  // 3. C99 / C11 / POSIX Math
  {
    using D1 = double (TRT_GUEST_ABI*)(double);
    using D2 = double (TRT_GUEST_ABI*)(double, double);
    using D3 = double (TRT_GUEST_ABI*)(double, double, double);
    using F1 = float (TRT_GUEST_ABI*)(float);
    using F2 = float (TRT_GUEST_ABI*)(float, float);
    using I1F = i32 (TRT_GUEST_ABI*)(float);
    using S1D = i16 (TRT_GUEST_ABI*)(double);

    auto cbrt_fn = resolve_fn<D1>("msvcrt.dll", "cbrt");
    auto expm1_fn = resolve_fn<D1>("msvcrt.dll", "expm1");
    auto log1p_fn = resolve_fn<D1>("msvcrt.dll", "log1p");
    auto fma_fn = resolve_fn<D3>("msvcrt.dll", "fma");
    auto fmax_fn = resolve_fn<D2>("msvcrt.dll", "fmax");
    auto fmin_fn = resolve_fn<D2>("msvcrt.dll", "fmin");
    auto hypot_fn = resolve_fn<D2>("msvcrt.dll", "hypot");
    auto copysign_fn = resolve_fn<D2>("msvcrt.dll", "copysign");
    auto chgsign_fn = resolve_fn<D1>("msvcrt.dll", "_chgsign");
    auto roundf_fn = resolve_fn<F1>("msvcrt.dll", "roundf");
    auto hypotf_fn = resolve_fn<F2>("msvcrt.dll", "hypotf");
    auto fpclassf_fn = resolve_fn<I1F>("msvcrt.dll", "_fpclassf");
    auto dclass_fn = resolve_fn<S1D>("msvcrt.dll", "_dclass");
    auto j0_fn = resolve_fn<D1>("msvcrt.dll", "_j0");

    check(cbrt_fn && expm1_fn && log1p_fn && fma_fn && fmax_fn && fmin_fn &&
          hypot_fn && copysign_fn && chgsign_fn && roundf_fn && hypotf_fn &&
          fpclassf_fn && dclass_fn && j0_fn, "lane3: C99/POSIX math exports resolve");
    check(fabs(cbrt_fn(27.0) - 3.0) < 1e-9 && fabs(expm1_fn(0.0)) < 1e-12 &&
          fabs(log1p_fn(0.0)) < 1e-12 && fma_fn(2.0, 3.0, 4.0) == 10.0,
          "lane3: cbrt/expm1/log1p/fma");
    check(fmax_fn(2.0, 5.0) == 5.0 && fmin_fn(2.0, 5.0) == 2.0 &&
          hypot_fn(3.0, 4.0) == 5.0 && copysign_fn(3.0, -1.0) == -3.0 &&
          chgsign_fn(4.0) == -4.0 && roundf_fn(2.6f) == 3.0f && hypotf_fn(3.0f, 4.0f) == 5.0f,
          "lane3: fmax/fmin/hypot/copysign/_chgsign/roundf/hypotf");
    check(fpclassf_fn(0.0f) == 0x0040 && dclass_fn(0.0) == 0 && fabs(j0_fn(0.0) - 1.0) < 1e-9,
          "lane3: _fpclassf/_dclass/_j0");
  }

  // 4. _mb* Multibyte & _l Locale Variants & Legacy msvcr* Forwarding
  {
    using GetMbcp = i32 (TRT_GUEST_ABI*)(void);
    using SetMbcp = i32 (TRT_GUEST_ABI*)(i32);
    using MbsLen = u64 (TRT_GUEST_ABI*)(const u8*);
    using MbsCpyS = i32 (TRT_GUEST_ABI*)(u8*, u64, const u8*);
    using MbsUprS = i32 (TRT_GUEST_ABI*)(u8*, u64);
    using MbsIcmp = i32 (TRT_GUEST_ABI*)(const u8*, const u8*);
    using StricmpL = i32 (TRT_GUEST_ABI*)(const char*, const char*, void*);
    using StrtodL = double (TRT_GUEST_ABI*)(const char*, char**, void*);
    using TolowerL = i32 (TRT_GUEST_ABI*)(i32, void*);
    using MbstowcsSL = i32 (TRT_GUEST_ABI*)(u64*, u16*, u64, const char*, u64, void*);

    auto getmbcp = resolve_fn<GetMbcp>("msvcrt.dll", "_getmbcp");
    auto setmbcp = resolve_fn<SetMbcp>("msvcrt.dll", "_setmbcp");
    auto mbslen = resolve_fn<MbsLen>("msvcrt.dll", "_mbslen");
    auto mbscpy_s = resolve_fn<MbsCpyS>("msvcrt.dll", "_mbscpy_s");
    auto mbsupr_s = resolve_fn<MbsUprS>("msvcrt.dll", "_mbsupr_s");
    auto mbsicmp = resolve_fn<MbsIcmp>("msvcrt.dll", "_mbsicmp");
    auto stricmp_l = resolve_fn<StricmpL>("msvcrt.dll", "_stricmp_l");
    auto strtod_l = resolve_fn<StrtodL>("msvcrt.dll", "_strtod_l");
    auto tolower_l = resolve_fn<TolowerL>("msvcrt.dll", "_tolower_l");
    auto mbstowcs_s_l = resolve_fn<MbstowcsSL>("msvcrt.dll", "_mbstowcs_s_l");

    check(getmbcp && setmbcp && mbslen && mbscpy_s && mbsupr_s && mbsicmp &&
          stricmp_l && strtod_l && tolower_l && mbstowcs_s_l,
          "lane3: _mb* & _l locale exports resolve");
    check(setmbcp(65001) == 0 && getmbcp() == 65001 && setmbcp(1252) == 0, "lane3: _setmbcp/_getmbcp");
    u8 mb[32] = {0};
    check(mbscpy_s(mb, sizeof(mb), (const u8*)"tiramisu") == 0 && mbslen(mb) == 8 &&
          mbsupr_s(mb, sizeof(mb)) == 0 && mbsicmp(mb, (const u8*)"tiramisu") == 0,
          "lane3: _mbscpy_s/_mbslen/_mbsupr_s/_mbsicmp");
    check(stricmp_l("Alpha", "ALPHA", nullptr) == 0 && fabs(strtod_l("3.5", nullptr, nullptr) - 3.5) < 1e-9 &&
          tolower_l('Z', nullptr) == 'z', "lane3: _stricmp_l/_strtod_l/_tolower_l");
    u64 conv = 0; u16 wout[16] = {0};
    check(mbstowcs_s_l(&conv, wout, 16, "abc", 15, nullptr) == 0 && conv == 4 && wout[0] == 'a' && wout[2] == 'c',
          "lane3: _mbstowcs_s_l");

    // Legacy msvcr80/90/100/110/120 forwarding
    for (const char* dll : {"msvcr80.dll", "msvcr90.dll", "msvcr100.dll", "msvcr110.dll", "msvcr120.dll"}) {
      check(resolve_fn<void*>(dll, "_sopen_s") != nullptr &&
            resolve_fn<void*>(dll, "_localtime64_s") != nullptr &&
            resolve_fn<void*>(dll, "_chsize_s") != nullptr &&
            resolve_fn<void*>(dll, "cbrt") != nullptr,
            "lane3: legacy msvcr* forwarding resolves");
    }
  }
}

static void test_run387_tlou_mf_and_portal_surface(void) {
  printf("[test_run387] MFCreateDXGISurfaceBuffer honest-fail + Portal surface\n");
  using CreateSurfFn = i32(TRT_GUEST_ABI*)(const void*, void*, u32, i32, void**);
  auto create_surf = resolve_fn<CreateSurfFn>("mfplat.dll", "MFCreateDXGISurfaceBuffer");
  check(create_surf != nullptr,
        "run387: mfplat!MFCreateDXGISurfaceBuffer resolves");
  static const u8 kIIDTexture2D[16] = {
      0xf2,0xaa,0x15,0x6f, 0x08,0xd2, 0x89,0x4e, 0x9a,0xb4,
      0x48,0x95,0x35,0xd3,0x4f,0x9c};
  static const u8 kIIDDXGISurface[16] = {
      0x6c,0xb5,0xfc,0xca, 0xc3,0x6a, 0x89,0x48, 0xbf,0x47,
      0x9e,0x23,0xbb,0xd2,0x60,0xec};
  static const u8 kIIDBogus[16] = {
      0x11,0x22,0x33,0x44, 0x55,0x66, 0x77,0x88, 0x99,0xaa,
      0xbb,0xcc,0xdd,0xee,0xff,0x00};
  void* surf = (void*)(uintptr_t)0x1234;
  check(create_surf && create_surf(kIIDTexture2D, surf, 0u, 0, nullptr) ==
                              (i32)0x80004003u,
        "run387: MFCreateDXGISurfaceBuffer null out -> E_POINTER");
  void* out = (void*)(uintptr_t)0xBAD;
  check(create_surf &&
            create_surf(kIIDTexture2D, surf, 0u, 0, &out) == (i32)0x80004001u &&
            out == nullptr,
        "run387: IID_ID3D11Texture2D -> E_NOTIMPL with null out");
  out = (void*)(uintptr_t)0xBAD;
  check(create_surf &&
            create_surf(kIIDDXGISurface, surf, 0u, 0, &out) == (i32)0x80004001u &&
            out == nullptr,
        "run387: IID_IDXGISurface -> E_NOTIMPL with null out");
  out = (void*)(uintptr_t)0xBAD;
  check(create_surf &&
            create_surf(kIIDBogus, surf, 0u, 0, &out) == (i32)0x80070057u &&
            out == nullptr,
        "run387: unknown riid -> E_INVALIDARG with null out");
  out = (void*)(uintptr_t)0xBAD;
  check(create_surf &&
            create_surf(nullptr, surf, 0u, 0, &out) == (i32)0x80070057u &&
            out == nullptr,
        "run387: null riid -> E_INVALIDARG");
  out = (void*)(uintptr_t)0xBAD;
  check(create_surf &&
            create_surf(kIIDTexture2D, nullptr, 0u, 0, &out) == (i32)0x80070057u &&
            out == nullptr,
        "run387: null surface -> E_INVALIDARG");

  // Portal os-fallback surface: oleaut32/odbc32 ordinals and named exports.
  static const struct { const char* mod; u16 ord; } kPortalOrd[] = {
      {"oleaut32.dll", 114}, {"oleaut32.dll", 161},
      {"oleaut32.dll", 184}, {"oleaut32.dll", 185},
      {"oleaut32.dll", 420}, {"odbc32.dll", 1}, {"odbc32.dll", 24},
  };
  for (const auto& e : kPortalOrd) {
    char lbl[96];
    snprintf(lbl, sizeof(lbl), "run387: %s ordinal #%u resolves", e.mod,
             (unsigned)e.ord);
    check(trt_resolve_export(e.mod, nullptr, e.ord) != nullptr, lbl);
  }
  static const struct { const char* mod; const char* sym; } kPortalName[] = {
      {"user32.dll", "GetDlgItemInt"},
      {"user32.dll", "SetDlgItemInt"},
      {"shlwapi.dll", "PathFindExtensionA"},
  };
  for (const auto& e : kPortalName) {
    char lbl[128];
    snprintf(lbl, sizeof(lbl), "run387: %s!%s resolves", e.mod, e.sym);
    check(trt_resolve_export(e.mod, e.sym, 0) != nullptr, lbl);
  }
}

static void test_run390_gta_and_thief_surface(void) {
  printf("[test_run390] GTA VC Nextgen + Thief mantle surface\n");
  using CloseFn = int(TRT_GUEST_ABI*)(void*);
  auto msg_close = resolve_fn<CloseFn>("crypt32.dll", "CryptMsgClose");
  check(msg_close && msg_close(nullptr) == 0,
        "run390: CryptMsgClose honest invalid-handle failure");
  using OleDrawFn = i32(TRT_GUEST_ABI*)(void*, u32, void*, const void*);
  auto ole_draw = resolve_fn<OleDrawFn>("ole32.dll", "OleDraw");
  check(ole_draw && ole_draw(nullptr, 1, nullptr, nullptr) ==
                        (i32)0x80004003 &&
            ole_draw((void*)0x1234, 1, nullptr, nullptr) == (i32)0x80004001,
        "run390: OleDraw E_POINTER/E_NOTIMPL");
  using SetSysCursorFn = int(TRT_GUEST_ABI*)(void*, u32);
  auto set_sys_cursor =
      resolve_fn<SetSysCursorFn>("user32.dll", "SetSystemCursor");
  check(set_sys_cursor && set_sys_cursor((void*)0x20002, 32512) == 1 &&
            set_sys_cursor(nullptr, 1) == 0,
        "run390: SetSystemCursor stores OCR_NORMAL, rejects bad id");
  using WmReaderFn = i32(TRT_GUEST_ABI*)(void*, u32, void**);
  auto wm_reader = resolve_fn<WmReaderFn>("wmvcore.dll", "WMCreateReader");
  auto wm_sync = resolve_fn<WmReaderFn>("wmvcore.dll", "WMCreateSyncReader");
  void* wm_out = (void*)0xBAD;
  check(wm_reader && wm_sync &&
            wm_reader(nullptr, 0, &wm_out) == (i32)0x80004001 &&
            wm_out == nullptr &&
            wm_sync(nullptr, 0, nullptr) == (i32)0x80004003,
        "run390: WMCreateReader/SyncReader honest E_NOTIMPL");
  check(trt_resolve_export("wmvcore.dll", "WMCreateWriter", 0) &&
            trt_resolve_export("wmvcore.dll", "WMCreateProfileManager", 0) &&
            trt_resolve_export("wmvcore.dll", "WMCreateWriterFileSink", 0),
        "run390: wmvcore writer/profile creators resolve");
  check(trt_resolve_export("atl80.dll", "#41", 0) &&
            trt_resolve_export("atl80.dll", "#42", 0),
        "run390: atl80 #41/#42 resolve (honest E_NOTIMPL)");
  const char* vc80[] = {"??2@YAPAXI@Z", "??3@YAXPAX@Z", "__p__commode",
                        "__p__fmode", "__set_app_type", "__setusermatherr",
                        "__wgetmainargs", "_cexit", "_configthreadlocale",
                        "_controlfp_s", "_exit", "_wcmdln"};
  bool vc80_ok = true;
  for (const char* n : vc80)
    vc80_ok = vc80_ok && trt_resolve_export("msvcr80.dll", n, 0) != nullptr;
  check(vc80_ok, "run390: msvcr80 GTA startup surface resolves");
  using GrFn = i32(TRT_GUEST_ABI*)(void*, void*, void*, void*);
  auto gr_init = resolve_fn<GrFn>("mantle64.dll", "grInitAndEnumerateGpus");
  check(gr_init && gr_init(nullptr, nullptr, nullptr, nullptr) == -2 &&
            trt_resolve_export("mantle64.dll", "grCreateDevice", 0) ==
                nullptr &&
            trt_resolve_export("mantle64.dll", "grCmdDraw", 0) &&
            trt_resolve_export("mantle64.dll", "grQueueSubmit", 0),
        "run390: mantle64 gr* GR_ERROR_UNAVAILABLE");
  using GeoFn = int(TRT_GUEST_ABI*)(unsigned, unsigned, char*, int, unsigned);
  auto geo_a = resolve_fn<GeoFn>("kernel32.dll", "GetGeoInfoA");
  check(geo_a && geo_a(244, 1, nullptr, 0, 0) == 0,
        "run390: GetGeoInfoA honest 0 like the W twin");
  using UsValueFn = int(TRT_GUEST_ABI*)(u64, const char*, const char*, u32*,
                                        void*, u32*, int, const void*, u32);
  auto us_value = resolve_fn<UsValueFn>("shlwapi.dll", "SHRegGetUSValueA");
  char us_buf[8] = {0};
  u32 us_cb = sizeof(us_buf);
  const char us_def[] = "dflt";
  check(us_value &&
            us_value(0x80000001ull, "Software\\TiramisuRun390Nope", "V",
                     nullptr, us_buf, &us_cb, 0, us_def, 5) == 0 &&
            strcmp(us_buf, "dflt") == 0 && us_cb == 5,
        "run390: SHRegGetUSValueA copies caller default on a miss");
  check(trt_resolve_export("advapi32.dll", "CloseKey", 0) != nullptr,
        "run390: advapi32 CloseKey resolves to RegCloseKey");
}

static void test_run392_rigs_msvcp140_and_mugen_modules(void) {
  printf("[test_run392] Rigs MSVCP140 ostream + MUGEN SDL1/pthread/resample\n");
  // Rigs of Rods: the five names that existed only in the msvcp120 table.
  void* cout140 = trt_resolve_export(
      "msvcp140.dll", "?cout@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A", 0);
  void* cout120 = trt_resolve_export(
      "msvcp120.dll", "?cout@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A", 0);
  check(cout140 && cout140 == cout120,
        "run392: MSVCP140 std::cout resolves to the shared cout buffer");
  using WidenFn = char(TRT_GUEST_ABI*)(void*, char);
  auto widen = resolve_fn<WidenFn>(
      "msvcp140.dll", "?widen@?$basic_ios@DU?$char_traits@D@std@@@std@@QEBADD@Z");
  check(widen && widen(cout140, 'x') == 'x',
        "run392: MSVCP140 basic_ios::widen resolves and widens");
  using ManipFn = void*(TRT_GUEST_ABI*)(void*, void*);
  auto manip = resolve_fn<ManipFn>(
      "msvcp140.dll",
      "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@P6AAEAV01@AEAV01@@Z@Z");
  check(manip && manip(cout140, nullptr) == cout140,
        "run392: MSVCP140 operator<<(manipulator) resolves, null is a no-op");
  check(trt_resolve_export("msvcp140.dll",
                           "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@_N@Z",
                           0) &&
            trt_resolve_export("msvcp140.dll",
                               "?put@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@D@Z",
                               0),
        "run392: MSVCP140 operator<<(bool) and put resolve");
  // MUGEN SDL 1.2: pure/state real, video honest-fail.
  using SdlInitFn = i32(TRT_GUEST_ABI*)(u32);
  auto sdl_init = resolve_fn<SdlInitFn>("SDL.dll", "SDL_Init");
  check(sdl_init && sdl_init(0x20) == -1 && sdl_init(0x1) == 0,
        "run392: SDL_Init(VIDEO) honest -1, TIMER succeeds");
  using SdlVideoFn = void*(TRT_GUEST_ABI*)(int, int, int, u32);
  auto sdl_video = resolve_fn<SdlVideoFn>("SDL.dll", "SDL_SetVideoMode");
  check(sdl_video && sdl_video(640, 480, 32, 0) == nullptr,
        "run392: SDL_SetVideoMode honest NULL");
  using SdlStrlcpyFn = size_t(TRT_GUEST_ABI*)(char*, const char*, size_t);
  auto sdl_strlcpy = resolve_fn<SdlStrlcpyFn>("SDL.dll", "SDL_strlcpy");
  char sdl_buf[8] = {0};
  check(sdl_strlcpy && sdl_strlcpy(sdl_buf, "tiramisu!", sizeof(sdl_buf)) == 9 &&
            strcmp(sdl_buf, "tiramis") == 0,
        "run392: SDL_strlcpy truncates with full-length return");
  using SdlPollFn = i32(TRT_GUEST_ABI*)(void*);
  auto sdl_poll = resolve_fn<SdlPollFn>("SDL.dll", "SDL_PollEvent");
  check(sdl_poll && sdl_poll(nullptr) == 0,
        "run392: SDL_PollEvent honestly reports no events");
  using SdlMapRgbFn = u32(TRT_GUEST_ABI*)(void*, u8, u8, u8);
  auto sdl_maprgb = resolve_fn<SdlMapRgbFn>("SDL.dll", "SDL_MapRGB");
  check(sdl_maprgb && sdl_maprgb(nullptr, 0x11, 0x22, 0x33) == 0xFF112233u,
        "run392: SDL_MapRGB packs ARGB");
  const char* sdl_all[] = {
      "SDL_AllocRW", "SDL_CreateRGBSurface", "SDL_EnableKeyRepeat",
      "SDL_Flip", "SDL_FreeRW", "SDL_FreeSurface", "SDL_GL_SetAttribute",
      "SDL_GL_SwapBuffers", "SDL_GetKeyName", "SDL_GetWMInfo",
      "SDL_JoystickEventState", "SDL_JoystickNumAxes",
      "SDL_JoystickNumButtons", "SDL_LockAudio", "SDL_Quit", "SDL_RWFromFP",
      "SDL_RWFromMem", "SDL_SetModuleHandle", "SDL_ShowCursor",
      "SDL_UnlockAudio", "SDL_UpperBlit", "SDL_getenv", "SDL_putenv",
      "SDL_strlcat"};
  bool sdl_ok = true;
  for (const char* n : sdl_all)
    sdl_ok = sdl_ok && trt_resolve_export("SDL.dll", n, 0) != nullptr;
  check(sdl_ok, "run392: whole MUGEN SDL.dll named surface resolves");
  // pthreadVC2: real mutex/cond side-table, create honest EAGAIN.
  using PtMutexFn = i32(TRT_GUEST_ABI*)(void*);
  using PtMutexInitFn = i32(TRT_GUEST_ABI*)(void*, const void*);
  auto pt_minit = resolve_fn<PtMutexInitFn>("pthreadVC2.dll", "pthread_mutex_init");
  auto pt_lock = resolve_fn<PtMutexFn>("pthreadVC2.dll", "pthread_mutex_lock");
  auto pt_unlock = resolve_fn<PtMutexFn>("pthreadVC2.dll", "pthread_mutex_unlock");
  auto pt_mdestroy =
      resolve_fn<PtMutexFn>("pthreadVC2.dll", "pthread_mutex_destroy");
  static char pt_mutex_storage[64];
  check(pt_minit && pt_lock && pt_unlock && pt_mdestroy &&
            pt_minit(pt_mutex_storage, nullptr) == 0 &&
            pt_lock(pt_mutex_storage) == 0 &&
            pt_unlock(pt_mutex_storage) == 0 &&
            pt_unlock(pt_mutex_storage) == 1 &&  // EPERM: not held
            pt_mdestroy(pt_mutex_storage) == 0,
        "run392: pthreadVC2 mutex lock/unlock/destroy real, double-unlock EPERM");
  using PtCreateFn = i32(TRT_GUEST_ABI*)(void*, const void*, void*, void*);
  auto pt_create = resolve_fn<PtCreateFn>("pthreadVC2.dll", "pthread_create");
  check(pt_create && pt_create(nullptr, nullptr, nullptr, nullptr) == 11,
        "run392: pthread_create honest EAGAIN");
  const char* pt_all[] = {
      "pthread_attr_destroy", "pthread_attr_init",
      "pthread_attr_setschedparam", "pthread_cond_destroy",
      "pthread_cond_init", "pthread_cond_signal", "pthread_cond_wait",
      "pthread_join"};
  bool pt_ok = true;
  for (const char* n : pt_all)
    pt_ok = pt_ok && trt_resolve_export("pthreadVC2.dll", n, 0) != nullptr;
  check(pt_ok, "run392: whole MUGEN pthreadVC2 named surface resolves");
  // libresample: real linear interpolation, factor 2 doubles the stream.
  using RsOpenFn = void*(TRT_GUEST_ABI*)(int, double, double);
  using RsProcessFn = i32(TRT_GUEST_ABI*)(void*, double, const float*, int,
                                          int, int*, float*, int);
  using RsCloseFn = void(TRT_GUEST_ABI*)(void*);
  auto rs_open = resolve_fn<RsOpenFn>("libresample.dll", "resample_open");
  auto rs_process = resolve_fn<RsProcessFn>("libresample.dll", "resample_process");
  auto rs_close = resolve_fn<RsCloseFn>("libresample.dll", "resample_close");
  void* rs_h = rs_open ? rs_open(0, 0.5, 4.0) : nullptr;
  float rs_in[4] = {0.0f, 1.0f, 2.0f, 3.0f};
  float rs_out[16] = {0};
  int rs_used = -1;
  int rs_written =
      (rs_h && rs_process)
          ? rs_process(rs_h, 2.0, rs_in, 4, 1, &rs_used, rs_out, 16)
          : -1;
  check(rs_h && rs_written == 8 && rs_out[0] == 0.0f && rs_out[1] == 0.5f &&
            rs_out[2] == 1.0f && rs_out[6] == 3.0f && rs_out[7] == 3.0f && rs_used == 4,
        "run392: libresample factor-2 linear interpolation is real");
  if (rs_h && rs_close) rs_close(rs_h);
  check(trt_resolve_export("libresample.dll", "resample_init", 0) &&
            trt_resolve_export("libresample.dll", "resample_deinit", 0) &&
            trt_resolve_export("libresample.dll", "resample_reset", 0),
        "run392: libresample init/deinit/reset resolve");
}

static void test_run395_rfactor_backyard_surface(void) {
  printf("[test_run395] rFactor + Backyard Baseball 01 missing exports\n");
  // Every new name must resolve through the normal export lookup.
  struct exp_ent { const char* mod; const char* sym; };
  const exp_ent new_exports[] = {
      {"advapi32.dll", "ImpersonateSelf"},
      {"kernel32.dll", "ConvertDefaultLocale"},
      {"kernel32.dll", "EnumResourceLanguagesA"},
      {"kernel32.dll", "WinExec"},
      {"kernel32.dll", "_lopen"}, {"kernel32.dll", "_lcreat"},
      {"kernel32.dll", "_lread"}, {"kernel32.dll", "_lwrite"},
      {"kernel32.dll", "_llseek"}, {"kernel32.dll", "_lclose"},
      {"winspool.drv", "DocumentPropertiesA"},
      {"user32.dll", "CreateCursor"},
      {"winmm.dll", "auxGetNumDevs"},
      {"winmm.dll", "auxGetDevCapsA"}, {"winmm.dll", "auxGetDevCapsW"},
      {"winmm.dll", "auxOutMessage"},
      {"winmm.dll", "auxSetVolume"}, {"winmm.dll", "auxGetVolume"},
  };
  bool all_resolve = true;
  for (const auto& e : new_exports)
    all_resolve = all_resolve && trt_resolve_export(e.mod, e.sym, 0) != nullptr;
  check(all_resolve, "run395: all rFactor/Backyard new exports resolve");
  check(trt_abi_arg_count("gdi32", "SetMapperFlags") == 2 &&
            trt_abi_arg_count("user32", "ToAsciiEx") == 6 &&
            trt_abi_arg_count("user32", "CheckRadioButton") == 4,
        "run395: x86 arity table entries for the 3 existing exports");

  using ImpFn = int(TRT_GUEST_ABI*)(u32);
  auto imp = resolve_fn<ImpFn>("advapi32.dll", "ImpersonateSelf");
  auto get_err = resolve_fn<u32(TRT_STDCALL*)()>("kernel32.dll", "GetLastError");
  check(imp && imp(0) == 1 && imp(2) == 1 && imp(3) == 1 &&
            imp(4) == 0 && get_err && get_err() == 87,
        "run395: ImpersonateSelf valid levels TRUE, level 4 FALSE + ERROR_INVALID_PARAMETER");

  using CvtFn = u32(TRT_GUEST_ABI*)(u32);
  auto cvt = resolve_fn<CvtFn>("kernel32.dll", "ConvertDefaultLocale");
  check(cvt && cvt(0x400) == 0x409 && cvt(0x800) == 0x409 &&
            cvt(0) == 0x409 && cvt(0x411) == 0x411,
        "run395: ConvertDefaultLocale maps defaults to 0x409, passes others through");

  using EnumLangFn = int(TRT_GUEST_ABI*)(void*, const char*, const char*, void*, i64);
  auto enum_lang = resolve_fn<EnumLangFn>("kernel32.dll", "EnumResourceLanguagesA");
  check(enum_lang && enum_lang(nullptr, (const char*)(uintptr_t)16,
                              (const char*)(uintptr_t)1, nullptr, 0) == 0 &&
            get_err && get_err() == 87,
        "run395: EnumResourceLanguagesA null callback FALSE + ERROR_INVALID_PARAMETER");

  using WinExecFn = u32(TRT_GUEST_ABI*)(const char*, u32);
  auto winexec = resolve_fn<WinExecFn>("kernel32.dll", "WinExec");
  check(winexec && winexec("Z:\\no-such-rfactor-app.exe", 1) <= 31,
        "run395: WinExec missing program returns <= 31");

  auto lopen = resolve_fn<int(TRT_GUEST_ABI*)(const char*, int)>("kernel32.dll", "_lopen");
  auto lcreat = resolve_fn<int(TRT_GUEST_ABI*)(const char*, int)>("kernel32.dll", "_lcreat");
  auto lread = resolve_fn<int(TRT_GUEST_ABI*)(int, void*, u32)>("kernel32.dll", "_lread");
  auto lwrite = resolve_fn<int(TRT_GUEST_ABI*)(int, const void*, u32)>("kernel32.dll", "_lwrite");
  auto llseek = resolve_fn<int(TRT_GUEST_ABI*)(int, int, int)>("kernel32.dll", "_llseek");
  auto lclose = resolve_fn<int(TRT_GUEST_ABI*)(int)>("kernel32.dll", "_lclose");
  check(lopen && lcreat && lread && lwrite && llseek && lclose,
        "run395: legacy HFILE exports resolve");
  if (lopen && lcreat && lread && lwrite && llseek && lclose) {
    trt_vfs_mount("Z:", ".");
    trt_vfs_set_cwd("Z:\\");
    char name[] = ".telemetry-lfile-XXXXXX";
    const int seed = mkstemp(name);
    if (seed >= 0) { close(seed); unlink(name); }
    char path[96];
    snprintf(path, sizeof(path), "Z:\\%s", name);
    const int missing = lopen("Z:\\no-such-rfactor-file.bin", 0);
    const int hf = lcreat(path, 0x80);
    const char payload[] = "rfactor";
    const int wrote = hf >= 0 ? lwrite(hf, payload, 7) : -2;
    const int pos0 = hf >= 0 ? llseek(hf, 0, 0) : -2;
    char back[8] = {0};
    const int got = hf >= 0 ? lread(hf, back, 7) : -2;
    const int endpos = hf >= 0 ? llseek(hf, 0, 2) : -2;
    const int closed = hf >= 0 ? lclose(hf) : -2;
    unlink(name);
    check(missing == -1 && hf >= 0 && wrote == 7 && pos0 == 0 &&
              got == 7 && memcmp(back, payload, 7) == 0 && endpos == 7 &&
              closed == 0,
          "run395: _lcreat/_lwrite/_llseek/_lread/_lclose round-trip + _lopen miss -1");
  }

  using DocPropsFn = i32(TRT_GUEST_ABI*)(void*, void*, const char*, void*,
                                        const void*, u32);
  auto docprops =
      resolve_fn<DocPropsFn>("winspool.drv", "DocumentPropertiesA");
  u8 dmout[156];
  memset(dmout, 0xCC, sizeof(dmout));
  const i32 sz = docprops ? docprops(nullptr, nullptr, nullptr, nullptr,
                                     nullptr, 0) : -1;
  const i32 filled = docprops
      ? docprops(nullptr, nullptr, "Tiramisu Printer", dmout, nullptr, 2)
      : -1;
  const u16 dm_size = *(const u16*)(dmout + 36);
  const u32 dm_fields = *(const u32*)(dmout + 40);
  u8 bad_in[156];
  memset(bad_in, 0, sizeof(bad_in));
  *(u16*)(bad_in + 36) = 9999;
  const i32 bad = docprops
      ? docprops(nullptr, nullptr, "x", dmout, bad_in, 3)
      : 0;
  check(sz == 156 && filled == 1 && dm_size == 156 &&
            (dm_fields & 0x1u) && (dm_fields & 0x2u) &&
            (dm_fields & 0x100u) &&
            memcmp(dmout, "Tiramisu Printer", 16) == 0 && bad == -1,
        "run395: DocumentPropertiesA size query + DM_OUT_BUFFER fill + bad IN size");

  using CreateCursorFn = void*(TRT_GUEST_ABI*)(void*, int, int, int, int,
                                               const void*, const void*);
  auto create_cursor =
      resolve_fn<CreateCursorFn>("user32.dll", "CreateCursor");
  u8 and_bits[32] = {0}, xor_bits[32] = {0};
  void* cur = create_cursor
      ? create_cursor(nullptr, 1, 2, 32, 32, and_bits, xor_bits)
      : nullptr;
  void* bad_cur = create_cursor
      ? create_cursor(nullptr, 0, 0, 32, 32, nullptr, xor_bits)
      : (void*)1;
  check(cur != nullptr && bad_cur == nullptr && get_err && get_err() == 87,
        "run395: CreateCursor valid handle + null bits NULL/ERROR_INVALID_PARAMETER");

  using AuxNumFn = u32(TRT_GUEST_ABI*)();
  using AuxCapsFn = u32(TRT_GUEST_ABI*)(u32, void*, u32);
  using AuxVolFn = u32(TRT_GUEST_ABI*)(u32, u32*);
  using AuxSetFn = u32(TRT_GUEST_ABI*)(u32, u32);
  using AuxMsgFn = u32(TRT_GUEST_ABI*)(u32, u32, u64, u64);
  auto aux_num = resolve_fn<AuxNumFn>("winmm.dll", "auxGetNumDevs");
  auto aux_caps_a = resolve_fn<AuxCapsFn>("winmm.dll", "auxGetDevCapsA");
  auto aux_caps_w = resolve_fn<AuxCapsFn>("winmm.dll", "auxGetDevCapsW");
  auto aux_vol = resolve_fn<AuxVolFn>("winmm.dll", "auxGetVolume");
  auto aux_set = resolve_fn<AuxSetFn>("winmm.dll", "auxSetVolume");
  auto aux_msg = resolve_fn<AuxMsgFn>("winmm.dll", "auxOutMessage");
  u8 aux_caps[64] = {0};
  u32 vol = 0;
  check(aux_num && aux_num() == 0 &&
            aux_caps_a && aux_caps_a(5, aux_caps, sizeof(aux_caps)) != 0 &&
            aux_caps_w && aux_caps_w(5, aux_caps, sizeof(aux_caps)) != 0 &&
            aux_set && aux_set(0, 0) == 2 &&
            aux_msg && aux_msg(0, 0, 0, 0) == 2 &&
            aux_vol && aux_vol(0, nullptr) == 11 && aux_vol(0, &vol) == 2,
        "run395: winmm aux* honest no-device results");
}

static void test_run391_onyx_libstdcxx_streams(void) {
  printf("[test_run391] OnyxSchool libstdc++ streams + rand_s\n");
  using RandSFn = i32(TRT_GUEST_ABI*)(u32*);
  auto rand_s_fn = resolve_fn<RandSFn>("msvcrt.dll", "rand_s");
  u32 rv = 0;
  check(rand_s_fn && rand_s_fn(&rv) == 0 && rand_s_fn(nullptr) != 0,
        "run391: msvcrt rand_s fills via CSPRNG, EINVAL on null");
  const char* k_mod = "libstdc++-6.dll";
  // locale impl block: refcount starts at 1, dtor frees at 0.
  using LocaleFn = void(TRT_GUEST_ABI*)(void*);
  auto locale_ctor = resolve_fn<LocaleFn>(k_mod, "_ZNSt6localeC1Ev");
  auto locale_dtor = resolve_fn<LocaleFn>(k_mod, "_ZNSt6localeD1Ev");
  void* loc = nullptr;
  if (locale_ctor) locale_ctor(&loc);
  check(loc && *(i32*)loc == 1, "run391: locale ctor impl refcount=1");
  if (locale_dtor) locale_dtor(&loc);
  check(loc == nullptr, "run391: locale dtor releases impl");
  // stringbuf sync + ostream write/insert into it, then getline out.
  static char fake_stream[64];
  static char fake_ios[64];
  memset(fake_stream, 0, sizeof(fake_stream));
  memset(fake_ios, 0, sizeof(fake_ios));
  using SyncFn = i32(TRT_GUEST_ABI*)(void*, char*, u64, u64);
  auto sync_fn = resolve_fn<SyncFn>(
      k_mod,
      "_ZNSt7__cxx1115basic_stringbufIcSt11char_traitsIcESaIcEE7_M_syncEPcyy");
  char seed[] = "hello 42\nsecond line\n";
  check(sync_fn && sync_fn(fake_stream, seed, strlen(seed), 64) == 0,
        "run391: stringbuf _M_sync adopts bytes");
  using InitFn = void(TRT_GUEST_ABI*)(void*, void*);
  auto init_fn = resolve_fn<InitFn>(
      k_mod,
      "_ZNSt9basic_iosIcSt11char_traitsIcEE4initEPSt15basic_streambufIcS1_E");
  if (init_fn) init_fn(fake_ios, fake_stream);
  using ExtractIntFn = void*(TRT_GUEST_ABI*)(void*, i32*);
  auto extract_int = resolve_fn<ExtractIntFn>(k_mod, "_ZNSirsERi");
  // "hello" is not an int: extraction must fail honestly, not invent.
  i32 iv = 777;
  check(extract_int && extract_int(fake_ios, &iv) == fake_ios,
        "run391: istream operator>>(int) returns stream");
  struct GxxStr { char* ptr; u64 len; union { char buf[16]; u64 cap; }; };
  GxxStr line{};
  line.ptr = line.buf;
  line.len = 0;
  line.buf[0] = 0;
  using GetlineFn = void*(TRT_GUEST_ABI*)(void*, GxxStr*, char);
  auto getline_fn = resolve_fn<GetlineFn>(
      k_mod,
      "_ZSt7getlineIcSt11char_traitsIcESaIcEERSt13basic_istreamIT_T0_ES7_"
      "RNSt7__cxx1112basic_stringIS4_S5_T1_EES4_");
  check(getline_fn && getline_fn(fake_ios, &line, '\n') == fake_ios &&
            line.len > 0,
        "run391: std::getline extracts a real line");
  // ostream write/insert resolve + vtable data resolves.
  const char* names[] = {
      "_ZNKSt5ctypeIcE13_M_widen_initEv", "_ZNSt8ios_baseC2Ev",
      "_ZNSt8ios_baseD2Ev",
      "_ZNSt9basic_iosIcSt11char_traitsIcEE5clearESt12_Ios_Iostate",
      "_ZNSt12__basic_fileIcED1Ev",
      "_ZNSt13basic_filebufIcSt11char_traitsIcEEC1Ev",
      "_ZNSt13basic_filebufIcSt11char_traitsIcEED1Ev",
      "_ZNSt13basic_filebufIcSt11char_traitsIcEE4openEPKcSt13_Ios_Openmode",
      "_ZNSt13basic_filebufIcSt11char_traitsIcEE5closeEv",
      "_ZNSt14basic_ifstreamIcSt11char_traitsIcEEC1EPKcSt13_Ios_Openmode",
      "_ZNSt14basic_ifstreamIcSt11char_traitsIcEED1Ev",
      "_ZNSt14basic_ofstreamIcSt11char_traitsIcEED1Ev",
      "_ZNSt7__cxx1118basic_stringstreamIcSt11char_traitsIcESaIcEED1Ev",
      "_ZNSo5writeEPKcx",
      "_ZNSolsEPSt15basic_streambufIcSt11char_traitsIcEE", "_ZNSolsEi",
      "_ZNSo9_M_insertIbEERSoT_", "_ZNSo9_M_insertIdEERSoT_",
      ("_ZSt16__ostream_insertIcSt11char_traitsIcEERSt13basic_ostreamIT_T0_"
       "ES6_PKS3_x"),
      "_ZTVNSt7__cxx1115basic_stringbufIcSt11char_traitsIcESaIcEEE",
      "_ZTTSt14basic_ifstreamIcSt11char_traitsIcEE",
      "_ZTTSt14basic_ofstreamIcSt11char_traitsIcEE",
      "_ZTTNSt7__cxx1118basic_stringstreamIcSt11char_traitsIcESaIcEEE",
  };
  bool all = true;
  for (const char* n : names)
    all = all && trt_resolve_export(k_mod, n, 0) != nullptr;
  check(all, "run391: libstdc++ stream/locale/vtable surface resolves");
  // filebuf open of a missing file fails honestly (nullptr).
  using OpenFn = void*(TRT_GUEST_ABI*)(void*, const char*, i32);
  auto open_fn = resolve_fn<OpenFn>(
      k_mod,
      "_ZNSt13basic_filebufIcSt11char_traitsIcEE4openEPKcSt13_Ios_Openmode");
  static char fake_fb[64];
  memset(fake_fb, 0, sizeof(fake_fb));
  check(open_fn &&
            open_fn(fake_fb, "Z:\\tiramisu-run391-nope.txt", 8) == nullptr,
        "run391: filebuf open missing file -> nullptr");
}

static void test_run389_wallpaper727_and_onyx_libstdcxx(void) {
  printf("[test_run389] SHGetImageList #727 + OnyxSchool libstdc++ core\n");
  using ShGetImageListFn = i32(TRT_GUEST_ABI*)(int, const void*, void**);
  auto get_image_list =
      resolve_fn<ShGetImageListFn>("shell32.dll", "SHGetImageList");
  auto get_image_list_ord =
      resolve_fn<ShGetImageListFn>("shell32.dll", "#727");
  check(get_image_list && get_image_list_ord &&
            get_image_list == get_image_list_ord,
        "run389: shell32 SHGetImageList resolves by name and #727");
  void* ppv = (void*)0xBAD;
  check(get_image_list &&
            get_image_list(0, nullptr, &ppv) == (i32)0x80004001 &&
            ppv == nullptr,
        "run389: SHGetImageList honest E_NOTIMPL, ppv nulled");
  check(get_image_list &&
            get_image_list(0, nullptr, nullptr) == (i32)0x80004003,
        "run389: SHGetImageList null ppv E_POINTER");

  using StrrevFn = char*(TRT_GUEST_ABI*)(char*);
  auto strrev_fn = resolve_fn<StrrevFn>("msvcrt.dll", "_strrev");
  char rev_buf[] = "abcdef";
  check(strrev_fn && strrev_fn(rev_buf) == rev_buf &&
            strcmp(rev_buf, "fedcba") == 0 && strrev_fn(nullptr) == nullptr,
        "run389: msvcrt _strrev reverses in place");
  check(trt_resolve_export("msvcrt.dll", "_fpreset", 0) != nullptr,
        "run389: msvcrt _fpreset resolves");

  // __cxx11 basic_string layout exercised end to end.
  struct GxxStr { char* ptr; u64 len; union { char buf[16]; u64 cap; }; };
  const char* k_mod = "libstdc++-6.dll";
  using AppendFn = GxxStr*(TRT_GUEST_ABI*)(GxxStr*, const char*);
  using MAppendFn = GxxStr*(TRT_GUEST_ABI*)(GxxStr*, const char*, u64);
  using ResizeFn = void(TRT_GUEST_ABI*)(GxxStr*, u64, char);
  using EraseFn = GxxStr*(TRT_GUEST_ABI*)(GxxStr*, u64, u64);
  using ReplaceFn = GxxStr*(TRT_GUEST_ABI*)(GxxStr*, u64, u64, const char*,
                                            u64);
  using FindFn = u64(TRT_GUEST_ABI*)(const GxxStr*, const char*, u64, u64);
  using AssignFn = GxxStr*(TRT_GUEST_ABI*)(GxxStr*, const GxxStr*);
  using MoveFn = void(TRT_GUEST_ABI*)(GxxStr*, GxxStr*);
  using DisposeFn = void(TRT_GUEST_ABI*)(GxxStr*);
  using ReserveFn = void(TRT_GUEST_ABI*)(GxxStr*, u64);
  using CreateFn = char*(TRT_GUEST_ABI*)(GxxStr*, u64*, u64);
  const char* k_pfx = "_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE";
  char sym[160];
  auto resolve_gxx = [&](const char* suffix) {
    snprintf(sym, sizeof(sym), "%s%s", k_pfx, suffix);
    return trt_resolve_export(k_mod, sym, 0);
  };
  auto append_fn = (AppendFn)resolve_gxx("6appendEPKc");
  auto m_append_fn = (MAppendFn)resolve_gxx("9_M_appendEPKcy");
  auto resize_fn = (ResizeFn)resolve_gxx("6resizeEyc");
  auto erase_fn = (EraseFn)resolve_gxx("8_M_eraseEyy");
  auto replace_fn = (ReplaceFn)resolve_gxx("10_M_replaceEyyPKcy");
  auto assign_fn = (AssignFn)resolve_gxx("9_M_assignERKS4_");
  auto move_fn = (MoveFn)resolve_gxx("C1EOS4_");
  auto dispose_fn = (DisposeFn)resolve_gxx("10_M_disposeEv");
  auto reserve_fn = (ReserveFn)resolve_gxx("7reserveEy");
  auto create_fn = (CreateFn)resolve_gxx("9_M_createERyy");
  auto find_fn = (FindFn)trt_resolve_export(
      k_mod,
      "_ZNKSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE4findEPKcyy", 0);
  auto rfind_fn = (FindFn)trt_resolve_export(
      k_mod,
      "_ZNKSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE5rfindEPKcyy", 0);
  check(append_fn && m_append_fn && resize_fn && erase_fn && replace_fn &&
            assign_fn && move_fn && dispose_fn && reserve_fn && create_fn &&
            find_fn && rfind_fn,
        "run389: libstdc++ basic_string core resolves");
  GxxStr s{};
  s.ptr = s.buf; s.len = 0; s.buf[0] = 0;
  check(append_fn && append_fn(&s, "hello") == &s && s.len == 5 &&
            s.ptr == s.buf && strcmp(s.ptr, "hello") == 0,
        "run389: basic_string SSO append stays local");
  check(m_append_fn && m_append_fn(&s, " world, this is long", 20) &&
            s.len == 25 && s.ptr != s.buf && s.cap >= 25 &&
            strcmp(s.ptr, "hello world, this is long") == 0,
        "run389: basic_string heap append grows past SSO");
  check(find_fn && find_fn(&s, "world", 0, 5) == 6 &&
            find_fn(&s, "nope", 0, 4) == ~0ull &&
            rfind_fn && rfind_fn(&s, "l", 25, 1) == 21,
        "run389: basic_string find/rfind");
  check(replace_fn && replace_fn(&s, 6, 5, "there", 5) &&
            strcmp(s.ptr, "hello there, this is long") == 0,
        "run389: basic_string _M_replace");
  check(erase_fn && erase_fn(&s, 4, 21) && s.len == 4 &&
            strcmp(s.ptr, "hell") == 0,
        "run389: basic_string _M_erase");
  check(resize_fn && (resize_fn(&s, 8, 'o'), s.len == 8 &&
                      strcmp(s.ptr, "helloooo") == 0),
        "run389: basic_string resize fills");
  GxxStr t{};
  t.ptr = t.buf; t.len = 0; t.buf[0] = 0;
  check(assign_fn && assign_fn(&t, &s) == &t &&
            strcmp(t.ptr, "helloooo") == 0 && t.ptr == t.buf,
        "run389: basic_string _M_assign copies into SSO");
  GxxStr u{};
  check(move_fn && (move_fn(&u, &s), u.len == 8 &&
                    strcmp(u.ptr, "helloooo") == 0 && s.len == 0 &&
                    s.ptr == s.buf),
        "run389: basic_string move ctor steals and empties source");
  u64 want_cap = 40;
  char* created = create_fn ? create_fn(&u, &want_cap, 15) : nullptr;
  check(created && want_cap >= 40,
        "run389: basic_string _M_create allocates requested capacity");
  if (created) {
    auto free_fn = resolve_fn<void(TRT_GUEST_ABI*)(void*)>("msvcrt.dll",
                                                           "free");
    if (free_fn) free_fn(created);
  }
  if (reserve_fn) reserve_fn(&t, 64);
  check(t.cap >= 64 && strcmp(t.ptr, "helloooo") == 0,
        "run389: basic_string reserve keeps contents");
  if (dispose_fn) { dispose_fn(&u); dispose_fn(&t); }
  check(trt_resolve_export(k_mod, "_ZSt16__throw_bad_castv", 0) &&
            trt_resolve_export(k_mod, "_ZSt19__throw_logic_errorPKc", 0) &&
            trt_resolve_export(k_mod, "_ZSt20__throw_length_errorPKc", 0) &&
            trt_resolve_export(k_mod, "_ZSt20__throw_out_of_rangePKc", 0) &&
            trt_resolve_export(k_mod,
                               "_ZSt24__throw_invalid_argumentPKc", 0) &&
            trt_resolve_export(k_mod,
                               "_ZSt24__throw_out_of_range_fmtPKcz", 0) &&
            trt_resolve_export("libgcc_s_seh-1.dll", "_Unwind_Resume", 0),
        "run389: __throw_*/_Unwind_Resume resolve (terminate, not called)");
}

static void test_run388_wallpaper_and_tlou_fault_surface(void) {
  printf("[test_run388] Wallpaper named surface + TLOU fault resolves\n");
  // ACL: InitializeAcl -> IsValidAcl true; AddMandatoryAce appends a
  // SYSTEM_MANDATORY_LABEL_ACE (0x11); a zeroed buffer is not valid.
  using InitAclFn = int(TRT_GUEST_ABI*)(void*, u32, u32);
  using IsValidAclFn = int(TRT_GUEST_ABI*)(const void*);
  using AddMandFn = int(TRT_GUEST_ABI*)(void*, u32, u32, u32, const void*);
  auto init_acl = resolve_fn<InitAclFn>("advapi32.dll", "InitializeAcl");
  auto is_valid_acl = resolve_fn<IsValidAclFn>("advapi32.dll", "IsValidAcl");
  auto add_mand = resolve_fn<AddMandFn>("advapi32.dll", "AddMandatoryAce");
  check(init_acl && is_valid_acl && add_mand,
        "run388: advapi32 ACL trio resolves");
  alignas(8) u8 acl_buf[128] = {};
  check(init_acl && init_acl(acl_buf, sizeof(acl_buf), 2) == 1 &&
            is_valid_acl && is_valid_acl(acl_buf) == 1,
        "run388: initialized ACL is valid");
  // SID S-1-16-8192 (medium integrity label).
  static const u8 k_label_sid[12] = {1, 1, 0, 0, 0, 0, 0, 16, 0, 32, 0, 0};
  check(add_mand && add_mand(acl_buf, 4, 0, 1, k_label_sid) == 1 &&
            is_valid_acl && is_valid_acl(acl_buf) == 1 &&
            acl_buf[8] == 0x11 && *(u16*)(acl_buf + 4) == 1,
        "run388: AddMandatoryAce appends label ACE, ACL stays valid");
  u8 zero_acl[16] = {};
  check(is_valid_acl && is_valid_acl(zero_acl) == 0 &&
            is_valid_acl(nullptr) == 0,
        "run388: zeroed/null ACL is invalid");
  check(add_mand && add_mand(acl_buf, 3, 0, 1, k_label_sid) == 0,
        "run388: AddMandatoryAce rejects bad revision");

  // ETW: no session is ever created.
  using StartTraceFn = u32(TRT_GUEST_ABI*)(u64*, const u16*, void*);
  using OpenTraceFn = u64(TRT_GUEST_ABI*)(void*);
  using CloseTraceFn = u32(TRT_GUEST_ABI*)(u64);
  auto start_trace = resolve_fn<StartTraceFn>("advapi32.dll", "StartTraceW");
  auto open_trace = resolve_fn<OpenTraceFn>("advapi32.dll", "OpenTraceW");
  auto close_trace = resolve_fn<CloseTraceFn>("advapi32.dll", "CloseTrace");
  u64 trace_handle = 0xBAD;
  u8 props[64] = {};
  check(start_trace && start_trace(&trace_handle, nullptr, props) == 50u &&
            trace_handle == 0,
        "run388: StartTraceW honest ERROR_NOT_SUPPORTED, no handle");
  check(open_trace && open_trace(props) == ~0ull,
        "run388: OpenTraceW INVALID_PROCESSTRACE_HANDLE");
  check(close_trace && close_trace(0) == 87u,
        "run388: CloseTrace(0) ERROR_INVALID_PARAMETER");
  check(trt_resolve_export("advapi32.dll", "ControlTraceW", 0) != nullptr &&
            trt_resolve_export("advapi32.dll", "ProcessTrace", 0) != nullptr,
        "run388: ControlTraceW/ProcessTrace resolve");

  // Nt*Key round-trip on the private hive.
  struct Ustr { u16 length; u16 max_length; u32 pad; const u16* buffer; };
  struct Oa {
    u32 length; u32 pad; void* root; const Ustr* name;
    u32 attrs; u32 pad2; void* sd; void* qos;
  };
  using NtCreateKeyFn = u32(TRT_GUEST_ABI*)(void**, u32, const void*, u32,
                                            const void*, u32, u32*);
  using NtSetValueFn = u32(TRT_GUEST_ABI*)(u64, const Ustr*, u32, u32,
                                           const void*, u32);
  using NtQueryValueFn = u32(TRT_GUEST_ABI*)(u64, const Ustr*, u32, void*,
                                             u32, u32*);
  using NtDeleteKeyFn = u32(TRT_GUEST_ABI*)(u64);
  auto nt_create = resolve_fn<NtCreateKeyFn>("ntdll.dll", "NtCreateKey");
  auto nt_set = resolve_fn<NtSetValueFn>("ntdll.dll", "NtSetValueKey");
  auto nt_query = resolve_fn<NtQueryValueFn>("ntdll.dll", "NtQueryValueKey");
  auto nt_delete = resolve_fn<NtDeleteKeyFn>("ntdll.dll", "NtDeleteKey");
  check(nt_create && nt_set && nt_query && nt_delete &&
            trt_resolve_export("ntdll.dll", "NtOpenKeyEx", 0) != nullptr,
        "run388: Nt*Key set resolves");
  static const u16 k_key_path[] = {
      '\\','R','e','g','i','s','t','r','y','\\','M','a','c','h','i','n','e',
      '\\','S','o','f','t','w','a','r','e','\\','T','i','r','a','m','i','s',
      'u','R','u','n','3','8','8'};
  Ustr key_name{(u16)sizeof(k_key_path), (u16)sizeof(k_key_path), 0,
                k_key_path};
  Oa oa{sizeof(Oa), 0, nullptr, &key_name, 0, 0, nullptr, nullptr};
  void* key_handle = nullptr;
  u32 disposition = 0;
  check(nt_create &&
            nt_create(&key_handle, 0xF003F, &oa, 0, nullptr, 0,
                      &disposition) == 0 &&
            key_handle != nullptr,
        "run388: NtCreateKey \\Registry\\Machine\\Software\\TiramisuRun388");
  static const u16 k_val_name[] = {'A','n','s','w','e','r'};
  Ustr val_name{(u16)sizeof(k_val_name), (u16)sizeof(k_val_name), 0,
                k_val_name};
  const u32 answer = 42;
  check(nt_set && key_handle &&
            nt_set((u64)(uintptr_t)key_handle, &val_name, 0, 4, &answer,
                   4) == 0,
        "run388: NtSetValueKey DWORD 42");
  u8 info[64] = {};
  u32 result_len = 0;
  check(nt_query && key_handle &&
            nt_query((u64)(uintptr_t)key_handle, &val_name, 2, info,
                     sizeof(info), &result_len) == 0 &&
            *(u32*)(info + 4) == 4 && *(u32*)(info + 8) == 4 &&
            *(u32*)(info + 12) == 42 && result_len == 16,
        "run388: NtQueryValueKey partial info returns the DWORD");
  u32 short_len = 0;
  check(nt_query && key_handle &&
            nt_query((u64)(uintptr_t)key_handle, &val_name, 2, info, 8,
                     &short_len) == 0x80000005u &&
            short_len == 16,
        "run388: NtQueryValueKey short buffer -> BUFFER_OVERFLOW + size");
  check(nt_delete && key_handle &&
            nt_delete((u64)(uintptr_t)key_handle) == 0,
        "run388: NtDeleteKey removes the key");

  // RtlFormatCurrentUserKeyPath + RtlGetLastNtStatus.
  struct UstrOut { u16 length; u16 max_length; u32 pad; u16* buffer; };
  using FmtPathFn = u32(TRT_GUEST_ABI*)(UstrOut*);
  using LastNtFn = u32(TRT_GUEST_ABI*)();
  auto fmt_path = resolve_fn<FmtPathFn>("ntdll.dll",
                                        "RtlFormatCurrentUserKeyPath");
  auto last_nt = resolve_fn<LastNtFn>("ntdll.dll", "RtlGetLastNtStatus");
  UstrOut path_out{};
  check(fmt_path && fmt_path(&path_out) == 0 && path_out.buffer &&
            path_out.length > 20 && path_out.buffer[0] == '\\',
        "run388: RtlFormatCurrentUserKeyPath returns a registry path");
  check(last_nt && last_nt() == 0, "run388: RtlGetLastNtStatus == 0");

  // CryptCAT / AppContainer / WOW64 honest fails.
  using CatOpenFn = void*(TRT_GUEST_ABI*)(const u16*, u32, void*, u32);
  auto cat_open = resolve_fn<CatOpenFn>("wintrust.dll", "CryptCATOpen");
  check(cat_open && cat_open(nullptr, 0, nullptr, 0) == nullptr &&
            trt_resolve_export("wintrust.dll", "CryptCATEnumerateMember",
                               0) != nullptr &&
            trt_resolve_export("wintrust.dll", "CryptCATClose", 0) != nullptr,
        "run388: CryptCATOpen no catalog, siblings resolve");
  using DeriveFn = i32(TRT_GUEST_ABI*)(const u16*, const u16*, void**);
  auto derive = resolve_fn<DeriveFn>(
      "userenv.dll", "DeriveAppContainerSidFromAppContainerName");
  void* sid_out = (void*)(uintptr_t)0xBAD;
  check(derive && derive(nullptr, nullptr, &sid_out) == (i32)0x80004001u &&
            sid_out == nullptr,
        "run388: DeriveAppContainerSid E_NOTIMPL, null SID");
  using Wow64CtxFn = int(TRT_GUEST_ABI*)(void*, void*);
  auto wow64_ctx = resolve_fn<Wow64CtxFn>("kernel32.dll",
                                          "Wow64GetThreadContext");
  u8 ctx_buf[64] = {};
  check(wow64_ctx && wow64_ctx(nullptr, ctx_buf) == 0,
        "run388: Wow64GetThreadContext FALSE (native PE64)");
  using PrivIconsFn = u32(TRT_GUEST_ABI*)(const u16*, int, int, int,
                                          void**, u32*, u32, u32);
  auto priv_icons = resolve_fn<PrivIconsFn>("shell32.dll",
                                            "PrivateExtractIconsW");
  check(priv_icons && priv_icons(nullptr, 0, 32, 32, nullptr, nullptr, 0,
                                 0) == 0,
        "run388: PrivateExtractIconsW null file -> 0");

  // TLOU fault 0x11b0edd named surface: every named API resolves now.
  static const struct { const char* mod; const char* sym; } kTlouFault[] = {
      {"advapi32.dll", "RegSetKeyValueW"},
      {"cfgmgr32.dll", "CM_Get_Device_ID_ListW"},
      {"cfgmgr32.dll", "CM_Get_Device_ID_List_SizeW"},
      {"crypt32.dll", "CryptMsgGetParam"},
      {"crypt32.dll", "CryptVerifyMessageSignature"},
      {"kernel32.dll", "GetNumberFormatEx"},
      {"kernel32.dll", "GetStringTypeExA"},
      {"kernel32.dll", "K32GetModuleInformation"},
      {"kernel32.dll", "LocalSize"},
      {"mfplat.dll", "MFCreateDXGISurfaceBuffer"},
      {"setupapi.dll", "SetupGetInfDriverStoreLocationW"},
      {"user32.dll", "GetLastInputInfo"},
      {"user32.dll", "SetKeyboardState"},
      {"winhttp.dll", "WinHttpGetDefaultProxyConfiguration"},
      {"wininet.dll", "InternetCreateUrlW"},
      {"wininet.dll", "InternetTimeToSystemTimeW"},
      {"ntdll.dll", "VerSetConditionMask"},
  };
  for (const auto& e : kTlouFault) {
    char lbl[128];
    snprintf(lbl, sizeof(lbl), "run388: %s!%s resolves", e.mod, e.sym);
    check(trt_resolve_export(e.mod, e.sym, 0) != nullptr, lbl);
  }
}


static void test_run397_fontinfo_cexit(void) {
  printf("[test_run397] GetFontResourceInfoW + _c_exit\n");
  using GfriFn = int(TRT_GUEST_ABI*)(const u16*, u32*, void*, u32);
  auto gfri = resolve_fn<GfriFn>("gdi32.dll", "GetFontResourceInfoW");
  auto cexit = resolve_fn<void(TRT_GUEST_ABI*)()>("msvcrt.dll", "_c_exit");
  check(gfri && cexit, "run397: GetFontResourceInfoW + _c_exit resolve");
  if (gfri) {
    const u16 missing[] = {'Z',':','\\','n','o','-','f','o','n','t','.','t','t','f',0};
    u32 size = 4; u32 num = 0;
    check(gfri(missing, &size, &num, 3) == 0,
          "run397: GetFontResourceInfoW missing file FALSE");
    check(gfri(nullptr, &size, &num, 3) == 0,
          "run397: GetFontResourceInfoW null name FALSE");
  }
  if (cexit) cexit();  // flush + return, must not exit or run atexit
  check(true, "run397: _c_exit returns to caller");
}

static void test_run404_alan_wake_surface() {
  // 1. Resolve all MSVCP100.dll symbols (12 absent + 3 x86_msvcp140.inc + basic_ostream ctor)
  static const char* const k_msvcp100_syms[] = {
      "??_7?$basic_ostream@DU?$char_traits@D@std@@@std@@6B@",
      "??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z",
      "?_Decref@facet@locale@std@@QAEPAV123@XZ",
      "?_Getgloballocale@locale@std@@CAPAV_Locimp@12@XZ",
      "?always_noconv@codecvt_base@std@@QBE_NXZ",
      "?_Incref@facet@locale@std@@QAEXXZ",
      "?_Getcat@?$codecvt@DDH@std@@SAIPAPBVfacet@locale@2@PBV42@@Z",
      "??1_Lockit@std@@QAE@XZ",
      "?id@?$codecvt@DDH@std@@2V0locale@2@A",
      "?_Fiopen@std@@YAPAU_iobuf@@PBDHH@Z",
      "?in@?$codecvt@DDH@std@@QBEHAAHPBD1AAPBDPAD3AAPAD@Z",
      "?unshift@?$codecvt@DDH@std@@QBEHAAHPAD1AAPAD@Z",
      "?out@?$codecvt@DDH@std@@QBEHAAHPBD1AAPBDPAD3AAPAD@Z",
      "?_Init@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEXXZ",
      "?getloc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QBE?AVlocale@2@XZ",
      "?clear@?$basic_ios@DU?$char_traits@D@std@@@std@@QAEXH_N@Z",
  };
  for (const char* sym : k_msvcp100_syms) {
    void* p = trt_resolve_module(nullptr, "msvcp100.dll", sym, 0);
    check(p != nullptr, sym);
  }

  // 2. Exercise codecvt<char,char,int> identity + always_noconv + facet incref/decref
  using GetcatFn = u64 (TRT_GUEST_ABI*)(void**, const void*);
  using AlwaysNoconvFn = u8 (TRT_GUEST_ABI*)(const void*);
  using IncrefFn = void (TRT_GUEST_ABI*)(void*);
  using DecrefFn = void* (TRT_GUEST_ABI*)(void*);
  using CodecvtConvFn = i32 (TRT_GUEST_ABI*)(const void*, void*, const char*, const char*,
                                             const char**, char*, char*, char**);
  using UnshiftFn = i32 (TRT_GUEST_ABI*)(const void*, void*, char*, char*, char**);

  auto getcat = resolve_fn<GetcatFn>("msvcp100.dll", "?_Getcat@?$codecvt@DDH@std@@SAIPAPBVfacet@locale@2@PBV42@@Z");
  auto always_noconv = resolve_fn<AlwaysNoconvFn>("msvcp100.dll", "?always_noconv@codecvt_base@std@@QBE_NXZ");
  auto incref = resolve_fn<IncrefFn>("msvcp100.dll", "?_Incref@facet@locale@std@@QAEXXZ");
  auto decref = resolve_fn<DecrefFn>("msvcp100.dll", "?_Decref@facet@locale@std@@QAEPAV123@XZ");
  auto cvt_in = resolve_fn<CodecvtConvFn>("msvcp100.dll", "?in@?$codecvt@DDH@std@@QBEHAAHPBD1AAPBDPAD3AAPAD@Z");
  auto cvt_out = resolve_fn<CodecvtConvFn>("msvcp100.dll", "?out@?$codecvt@DDH@std@@QBEHAAHPBD1AAPBDPAD3AAPAD@Z");
  auto cvt_unshift = resolve_fn<UnshiftFn>("msvcp100.dll", "?unshift@?$codecvt@DDH@std@@QBEHAAHPAD1AAPAD@Z");

  void* facet = nullptr;
  check(getcat && getcat(&facet, nullptr) > 0 && facet != nullptr, "run404: codecvt _Getcat creates facet");
  check(always_noconv && always_noconv(facet) == 1, "run404: codecvt always_noconv returns true");
  if (facet && incref && decref) {
    incref(facet);
    void* kept = decref(facet);
    check(kept == facet, "run404: facet _Incref/_Decref keeps facet alive when ref > 0");
  }
  if (facet && cvt_in && cvt_out && cvt_unshift) {
    int state = 0;
    const char src[] = "AlanWake";
    char dst[16] = {};
    const char* from_next = nullptr;
    char* to_next = nullptr;
    i32 rc_in = cvt_in(facet, &state, src, src + 8, &from_next, dst, dst + sizeof(dst), &to_next);
    check(rc_in == 3 && from_next == src && to_next == dst,
          "run404: codecvt::in returns noconv(3), caller copies");
    char dst2[16] = {};
    from_next = nullptr;
    to_next = nullptr;
    i32 rc_out = cvt_out(facet, &state, src, src + 8, &from_next, dst2, dst2 + sizeof(dst2), &to_next);
    check(rc_out == 3 && from_next == src && to_next == dst2,
          "run404: codecvt::out returns noconv(3), caller copies");
    char* unshift_next = nullptr;
    i32 rc_un = cvt_unshift(facet, &state, dst2, dst2 + sizeof(dst2), &unshift_next);
    check((rc_un == 0 || rc_un == 3) && unshift_next == dst2, "run404: codecvt::unshift");
  }

  // 3. _Fiopen on a temp file
  using FiopenFn = void* (TRT_GUEST_ABI*)(const char*, i32, i32);
  using FcloseFn = i32 (TRT_GUEST_ABI*)(void*);
  auto fiopen = resolve_fn<FiopenFn>("msvcp100.dll", "?_Fiopen@std@@YAPAU_iobuf@@PBDHH@Z");
  auto fclose_fn = resolve_fn<FcloseFn>("msvcr100.dll", "fclose");
  if (fiopen && fclose_fn) {
    char tmp_path[128];
    snprintf(tmp_path, sizeof(tmp_path), "/tmp/trt_run404_fiopen_%d.tmp", (int)getpid());
    void* f = fiopen(tmp_path, 0x0001 /* _S_out */ | 0x0200 /* _S_trunc */, 0x40);
    check(f != nullptr, "run404: _Fiopen opens temp file for write");
    if (f) fclose_fn(f);
    remove(tmp_path);
  }

  // 4. MSVCR100: wcsncpy_s & strerror_s
  using WcsncpySFn = i32 (TRT_GUEST_ABI*)(u16*, u64, const u16*, u64);
  using StrerrorSFn = i32 (TRT_GUEST_ABI*)(char*, u64, i32);
  auto wcsncpy_s_fn = resolve_fn<WcsncpySFn>("msvcr100.dll", "wcsncpy_s");
  auto strerror_s_fn = resolve_fn<StrerrorSFn>("msvcr100.dll", "strerror_s");
  check(wcsncpy_s_fn != nullptr && strerror_s_fn != nullptr, "run404: msvcr100 wcsncpy_s/strerror_s resolved");
  if (wcsncpy_s_fn) {
    u16 dst[8] = {};
    const u16 src[5] = {'t', 'e', 's', 't', 0};
    check(wcsncpy_s_fn(dst, 8, src, 4) == 0 && dst[0] == 't' && dst[3] == 't' && dst[4] == 0,
          "run404: wcsncpy_s copies string");
    check(wcsncpy_s_fn(nullptr, 8, src, 4) == EINVAL, "run404: wcsncpy_s null dst returns EINVAL");
  }
  if (strerror_s_fn) {
    char ebuf[64] = {};
    check(strerror_s_fn(ebuf, sizeof(ebuf), EINVAL) == 0 && ebuf[0] != '\0',
          "run404: strerror_s formats EINVAL");
    check(strerror_s_fn(nullptr, 64, EINVAL) == EINVAL, "run404: strerror_s null buf returns EINVAL");
  }

  // 5. USER32: UnloadKeyboardLayout
  using LoadKbdAFn = void* (TRT_STDCALL*)(const char*, u32);
  using UnloadKbdFn = int (TRT_STDCALL*)(void*);
  auto load_kbd = resolve_fn<LoadKbdAFn>("user32.dll", "LoadKeyboardLayoutA");
  auto unload_kbd = resolve_fn<UnloadKbdFn>("user32.dll", "UnloadKeyboardLayout");
  check(load_kbd && unload_kbd, "run404: user32 LoadKeyboardLayoutA/UnloadKeyboardLayout resolved");
  if (load_kbd && unload_kbd) {
    check(unload_kbd((void*)(uintptr_t)0xDEADBEEFu) == 0, "run404: UnloadKeyboardLayout invalid handle fails");
    void* hkl = load_kbd("00000409", 0);
    check(hkl != nullptr && unload_kbd(hkl) == 1, "run404: UnloadKeyboardLayout unloads loaded handle");
    check(unload_kbd(hkl) == 0, "run404: UnloadKeyboardLayout fails on already-unloaded handle");
  }
}

static void test_run408_backyard_wide_msvcp140_and_gdiplus() {
  // BackyardBaseball01: 28 MSVCP140 x86 wide-iostream/locale names absent
  // from master (run408 audit); resolve each via msvcp140.dll.
  static const char* const k_syms[] = {
      "??0?$basic_ios@_WU?$char_traits@_W@std@@@std@@IAE@XZ",
      "??0?$basic_iostream@_WU?$char_traits@_W@std@@@std@@QAE@PAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@@Z",
      "??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IAE@XZ",
      "??1?$basic_ios@_WU?$char_traits@_W@std@@@std@@UAE@XZ",
      "??1?$basic_iostream@_WU?$char_traits@_W@std@@@std@@UAE@XZ",
      "??1?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UAE@XZ",
      "??6?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QAEAAV01@_K@Z",
      "?_Fiopen@std@@YAPAU_iobuf@@PB_WHH@Z",
      "?_Getcat@?$ctype@_W@std@@SAIPAPBVfacet@locale@2@PBV42@@Z",
      "?_Getcvt@_Locinfo@std@@QBE?AU_Cvtvec@@XZ",
      "?_Init@locale@std@@CAPAV_Locimp@12@_N@Z",
      "?_Lock@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UAEXXZ",
      "?_Osfx@?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QAEXXZ",
      "?_Unlock@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UAEXXZ",
      "?flush@?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QAEAAV12@XZ",
      "?getloc@ios_base@std@@QBE?AVlocale@2@XZ",
      "?id@?$numpunct@D@std@@2V0locale@2@A",
      "?imbue@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MAEXABVlocale@2@@Z",
      "?setbuf@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MAEPAV12@PA_W_J@Z",
      "?showmanyc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MAE_JXZ",
      "?sputc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QAEG_W@Z",
      "?sputn@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QAE_JPB_W_J@Z",
      "?sync@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MAEHXZ",
      "?uflow@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MAEGXZ",
      "?unshift@?$codecvt@DDU_Mbstatet@@@std@@QBEHAAU_Mbstatet@@PAD1AAPAD@Z",
      "?widen@?$ctype@_W@std@@QBE_WD@Z",
      "?xsgetn@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MAE_JPA_W_J@Z",
      "?xsputn@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MAE_JPB_W_J@Z",
  };
  for (const char* sym : k_syms) {
    check(trt_resolve_module(nullptr, "msvcp140.dll", sym, 0) != nullptr, sym);
  }
  // Semantics: ctype<wchar_t>::widen, codecvt<char>::unshift, wide _Fiopen.
  using WidenFn = u16 (TRT_GUEST_ABI*)(const void*, char);
  auto widen = resolve_fn<WidenFn>("msvcp140.dll", "?widen@?$ctype@_W@std@@QBE_WD@Z");
  check(widen && widen(nullptr, 'A') == (u16)'A', "run408: ctype<wchar_t>::widen");
  using UnshiftFn = i32 (TRT_GUEST_ABI*)(const void*, void*, char*, char*, char**);
  auto unshift = resolve_fn<UnshiftFn>(
      "msvcp140.dll", "?unshift@?$codecvt@DDU_Mbstatet@@@std@@QBEHAAU_Mbstatet@@PAD1AAPAD@Z");
  if (unshift) {
    int state = 0;
    char buf[8] = {};
    char* next = nullptr;
    check(unshift(nullptr, &state, buf, buf + sizeof(buf), &next) == 0 && next == buf,
          "run408: codecvt<char>::unshift identity");
  }
  using FiopenWFn = void* (TRT_GUEST_ABI*)(const u16*, i32, i32);
  using FcloseFn = i32 (TRT_GUEST_ABI*)(void*);
  auto fiopen_w = resolve_fn<FiopenWFn>("msvcp140.dll", "?_Fiopen@std@@YAPAU_iobuf@@PB_WHH@Z");
  auto fclose_fn = resolve_fn<FcloseFn>("msvcr140.dll", "fclose");
  if (fiopen_w && fclose_fn) {
    char narrow[128];
    snprintf(narrow, sizeof(narrow), "/tmp/trt_run408_fiopen_%d.tmp", (int)getpid());
    u16 wide_path[128] = {};
    for (size_t i = 0; narrow[i] && i + 1 < 128; ++i) wide_path[i] = (u16)(u8)narrow[i];
    void* f = fiopen_w(wide_path, 0x0001 /* _S_out */ | 0x0200 /* _S_trunc */, 0x40);
    check(f != nullptr, "run408: wide _Fiopen opens temp file for write");
    if (f) fclose_fn(f);
    remove(narrow);
  }
  // AngryBirds gdiplus font-family surface: implemented earlier, untested.
  using NewColFn = i32 (TRT_GUEST_ABI*)(void**);
  using ListFn = i32 (TRT_GUEST_ABI*)(void*, i32, void**, i32*);
  using CloneFn = i32 (TRT_GUEST_ABI*)(void*, void**);
  using MetricFn = i32 (TRT_GUEST_ABI*)(void*, i32, u16*);
  using AvailFn = i32 (TRT_GUEST_ABI*)(void*, i32, i32*);
  using HeightFn = i32 (TRT_GUEST_ABI*)(void*, void*, float*);
  using StyleFn = i32 (TRT_GUEST_ABI*)(void*, i32*);
  auto ncol = resolve_fn<NewColFn>("gdiplus.dll", "GdipNewInstalledFontCollection");
  auto flst = resolve_fn<ListFn>("gdiplus.dll", "GdipGetFontCollectionFamilyList");
  auto clone = resolve_fn<CloneFn>("gdiplus.dll", "GdipCloneFontFamily");
  auto ascent = resolve_fn<MetricFn>("gdiplus.dll", "GdipGetCellAscent");
  auto descent = resolve_fn<MetricFn>("gdiplus.dll", "GdipGetCellDescent");
  auto spacing = resolve_fn<MetricFn>("gdiplus.dll", "GdipGetLineSpacing");
  auto avail = resolve_fn<AvailFn>("gdiplus.dll", "GdipIsStyleAvailable");
  auto height = resolve_fn<HeightFn>("gdiplus.dll", "GdipGetFontHeight");
  auto style = resolve_fn<StyleFn>("gdiplus.dll", "GdipGetFontStyle");
  void* col = nullptr;
  void* fam = nullptr;
  i32 found = 0;
  check(ncol && ncol(&col) == 0 && col && flst && flst(col, 1, &fam, &found) == 0 &&
            found == 1 && fam,
        "run408: gdiplus installed font collection family");
  void* cloned = nullptr;
  check(clone && fam && clone(fam, &cloned) == 0 && cloned && cloned != fam,
        "run408: GdipCloneFontFamily");
  u16 asc = 0, desc = 0, spc = 0;
  i32 av = 0;
  check(ascent && descent && spacing && fam && ascent(fam, 0, &asc) == 0 && asc > 0 &&
            descent(fam, 0, &desc) == 0 && desc > 0 && spacing(fam, 0, &spc) == 0 &&
            spc >= asc,
        "run408: gdiplus cell ascent/descent/line spacing");
  check(avail && fam && avail(fam, 0, &av) == 0 && av == 1,
        "run408: GdipIsStyleAvailable regular");
  float h = 0.0f;
  i32 sty = -1;
  check(height && fam && height(fam, nullptr, &h) == 0 && h > 0.0f,
        "run408: GdipGetFontHeight");
  check(style && fam && style(fam, &sty) == 0 && sty == 0, "run408: GdipGetFontStyle");
  check(clone && clone(nullptr, &cloned) != 0, "run408: GdipCloneFontFamily null fails");
}


// run412: Avatar Legends surface (qwave QoS, MFCreateMFByteStreamOnStream,
// icu ucal/uenum, MSVCP140 ios_base virtual dtor) + Rigs of Rods audit.
namespace {
struct FakeIStream {
  const void** vtbl = nullptr;
  std::vector<u8> data;
  u64 pos = 0;
  u32 ref = 1;
};
i32 TRT_GUEST_ABI fake_is_qi(void* s, const u8*, void** out) {
  if (!out) return (i32)0x80004003u;
  *out = s;
  return 0;
}
u32 TRT_GUEST_ABI fake_is_addref(void* s) { return ++((FakeIStream*)s)->ref; }
u32 TRT_GUEST_ABI fake_is_release(void* s) { return --((FakeIStream*)s)->ref; }
i32 TRT_GUEST_ABI fake_is_read(void* s, u8* buf, u32 cb, u32* read) {
  auto* f = (FakeIStream*)s;
  u32 n = 0;
  while (n < cb && f->pos < f->data.size()) buf[n++] = f->data[f->pos++];
  if (read) *read = n;
  return n == cb ? 0 : 1;  // S_FALSE on short read, like a real IStream
}
i32 TRT_GUEST_ABI fake_is_write(void* s, const u8* buf, u32 cb, u32* written) {
  auto* f = (FakeIStream*)s;
  for (u32 i = 0; i < cb; ++i) {
    if (f->pos < f->data.size()) f->data[f->pos] = buf[i];
    else f->data.push_back(buf[i]);
    ++f->pos;
  }
  if (written) *written = cb;
  return 0;
}
i32 TRT_GUEST_ABI fake_is_seek(void* s, i64 move, u32 origin, u64* new_pos) {
  auto* f = (FakeIStream*)s;
  i64 base = origin == 1 ? (i64)f->pos
             : origin == 2 ? (i64)f->data.size() : 0;
  i64 next = base + move;
  if (next < 0) return (i32)0x80070057u;
  f->pos = (u64)next;
  if (new_pos) *new_pos = f->pos;
  return 0;
}
i32 TRT_GUEST_ABI fake_is_setsize(void* s, u64 size) {
  ((FakeIStream*)s)->data.resize((size_t)size);
  return 0;
}
i32 TRT_GUEST_ABI fake_is_stat(void* s, u8* stat, u32) {
  memset(stat, 0, 128);
  *(u64*)(stat + 16) = ((FakeIStream*)s)->data.size();  // STATSTG.cbSize
  *(u32*)(stat + 48) = 2;  // STATSTG.grfMode = STGM_READWRITE
  return 0;
}
i32 TRT_GUEST_ABI fake_is_commit(void*, u32) { return 0; }
const void* g_fake_istream_vtbl[14] = {
    (const void*)&fake_is_qi,      (const void*)&fake_is_addref,
    (const void*)&fake_is_release, (const void*)&fake_is_read,
    (const void*)&fake_is_write,  (const void*)&fake_is_seek,
    (const void*)&fake_is_setsize, nullptr,
    (const void*)&fake_is_commit,  nullptr,
    nullptr,                       nullptr,
    (const void*)&fake_is_stat,    nullptr,
};
}  // namespace


// run413: Stick Fight CryptVerifySignatureA/W, Megabonk OpenInputDesktop /
// StackWalkEx, ilomilo __crtSetUnhandledExceptionFilter.
static void test_run413_stickfight_megabonk_ilomilo(void) {
  printf("[test_run413] CryptVerifySignature/OpenInputDesktop/StackWalkEx/"
         "__crtSetUnhandledExceptionFilter\n");
  using CryptVerifyFn = i32(TRT_GUEST_ABI*)(u64, const u8*, u32, u64,
                                            const void*, u32);
  auto verify_a = resolve_fn<CryptVerifyFn>("advapi32.dll",
                                            "CryptVerifySignatureA");
  auto verify_w = resolve_fn<CryptVerifyFn>("advapi32.dll",
                                            "CryptVerifySignatureW");
  check(verify_a && verify_w,
        "run413: advapi32 CryptVerifySignatureA/W resolve");
  if (verify_a && verify_w) {
    const u8 sig[4] = {1, 2, 3, 4};
    check(verify_a(0, sig, 4, 1, nullptr, 0) == 0,
          "run413: CryptVerifySignatureA null hash fails");
    check(verify_a(1, nullptr, 4, 1, nullptr, 0) == 0,
          "run413: CryptVerifySignatureA null signature fails");
    check(verify_a(1, sig, 0, 1, nullptr, 0) == 0,
          "run413: CryptVerifySignatureA empty signature fails");
    check(verify_a(1, sig, 4, 0, nullptr, 0) == 0,
          "run413: CryptVerifySignatureA null pubkey fails");
    // No verification backend: a well-formed call must still never claim a
    // signature is valid.
    check(verify_a(1, sig, 4, 1, nullptr, 0) == 0,
          "run413: CryptVerifySignatureA never fakes a valid signature");
    check(verify_w(1, sig, 4, 1, nullptr, 0) == 0,
          "run413: CryptVerifySignatureW never fakes a valid signature");
  }
  using OpenInputDesktopFn = void*(TRT_STDCALL*)(u32, int, u32);
  using CloseDesktopFn = i32(TRT_STDCALL*)(void*);
  auto open_input = resolve_fn<OpenInputDesktopFn>("user32.dll",
                                                   "OpenInputDesktop");
  auto close_desktop = resolve_fn<CloseDesktopFn>("user32.dll",
                                                  "CloseDesktop");
  check(open_input && close_desktop,
        "run413: user32 OpenInputDesktop/CloseDesktop resolve");
  if (open_input && close_desktop) {
    void* desk = open_input(0, 0, 0x1FFu);
    check(desk != nullptr, "run413: OpenInputDesktop returns a handle");
    if (desk)
      check(close_desktop(desk) == 1,
            "run413: CloseDesktop accepts the OpenInputDesktop handle");
  }
  using StackWalkExFn = i32(TRT_GUEST_ABI*)(u32, void*, void*, void*, void*,
                                            void*, void*, void*, void*, u32);
  auto stack_walk_ex = resolve_fn<StackWalkExFn>("dbghelp.dll", "StackWalkEx");
  check(stack_walk_ex != nullptr, "run413: dbghelp StackWalkEx resolves");
  if (stack_walk_ex) {
    check(stack_walk_ex(0x8664, nullptr, nullptr, nullptr, nullptr, nullptr,
                        nullptr, nullptr, nullptr, 0) == 0,
          "run413: StackWalkEx null frame fails");
    u8 frame[256] = {};
    check(stack_walk_ex(0x8664, nullptr, nullptr, frame, nullptr, nullptr,
                        nullptr, nullptr, nullptr, 0) == 0,
          "run413: StackWalkEx fabricates no frames (honest FALSE)");
  }
  check(trt_resolve_export("msvcr110.dll",
                           "__crtSetUnhandledExceptionFilter", 0) != nullptr,
        "run413: msvcr110 __crtSetUnhandledExceptionFilter resolves");
  check(trt_resolve_export("msvcr120.dll",
                           "__crtSetUnhandledExceptionFilter", 0) != nullptr,
        "run413: msvcr120 __crtSetUnhandledExceptionFilter resolves");
}

// run416: Spider-Man Remastered os-fallback surface -- SetCurrentConsoleFontEx
// (+ GetCurrentConsoleFontEx round-trip), SetupDiOpenDeviceInterfaceW,
// SetupDiGetDeviceInterfacePropertyW.
static void test_run416_spiderman_console_setupapi(void) {
  printf("[test_run416] SetCurrentConsoleFontEx / SetupDi interface surface\n");
  struct console_font_infoex {
    u32 cb_size;
    u32 n_font;
    u16 font_width, font_height;
    u32 font_family;
    u32 font_weight;
    u16 face_name[32];
  };
  using GetStdHandleFn = void*(TRT_GUEST_ABI*)(u32);
  using SetFontFn = i32(TRT_GUEST_ABI*)(void*, i32, void*);
  using GetFontFn = i32(TRT_GUEST_ABI*)(void*, i32, void*);
  auto get_std = resolve_fn<GetStdHandleFn>("kernel32.dll", "GetStdHandle");
  auto set_font = resolve_fn<SetFontFn>("kernel32.dll", "SetCurrentConsoleFontEx");
  auto get_font = resolve_fn<GetFontFn>("kernel32.dll", "GetCurrentConsoleFontEx");
  check(set_font && get_font,
        "run416: kernel32 Set/GetCurrentConsoleFontEx resolve");
  if (set_font && get_font) {
    void* hout = get_std ? get_std(0xFFFFFFF5u) : nullptr;
    check(hout != nullptr, "run416: GetStdHandle returns output handle");
    console_font_infoex font{};
    font.cb_size = sizeof(font);
    font.n_font = 7;
    font.font_width = 9;
    font.font_height = 18;
    font.font_family = 0x36;
    font.font_weight = 700;
    const char* face = "Courier New";
    for (u32 i = 0; face[i] && i < 31; ++i) font.face_name[i] = (u16)(u8)face[i];
    check(set_font(nullptr, 0, &font) == 0,
          "run416: SetCurrentConsoleFontEx null handle fails");
    check(set_font(hout, 0, nullptr) == 0,
          "run416: SetCurrentConsoleFontEx null struct fails");
    console_font_infoex small{};
    small.cb_size = 8;
    check(set_font(hout, 0, &small) == 0,
          "run416: SetCurrentConsoleFontEx short cbSize fails");
    check(trt_GetLastError() == 87,
          "run416: short cbSize sets ERROR_INVALID_PARAMETER");
    check(set_font(hout, 0, &font) == 1,
          "run416: SetCurrentConsoleFontEx valid call succeeds");
    console_font_infoex out{};
    out.cb_size = sizeof(out);
    check(get_font(nullptr, 0, &out) == 0,
          "run416: GetCurrentConsoleFontEx null handle fails");
    check(get_font(hout, 0, nullptr) == 0,
          "run416: GetCurrentConsoleFontEx null struct fails");
    out.cb_size = 4;
    check(get_font(hout, 0, &out) == 0,
          "run416: GetCurrentConsoleFontEx short cbSize fails");
    out = {};
    out.cb_size = sizeof(out);
    check(get_font(hout, 0, &out) == 1,
          "run416: GetCurrentConsoleFontEx valid call succeeds");
    bool same = out.cb_size == sizeof(out) && out.n_font == 7 &&
                out.font_width == 9 && out.font_height == 18 &&
                out.font_family == 0x36 && out.font_weight == 700;
    for (u32 i = 0; same && i < 32; ++i) {
      if (out.face_name[i] != font.face_name[i]) same = false;
    }
    check(same, "run416: console font getter round-trips the set font");
  }

  struct sp_iface_data {
    u32 cb_size;
    u8 guid[16];
    u32 flags;
    void* reserved;
  };
  using HidGuidFn = void (TRT_GUEST_ABI*)(void*);
  using GetClassDevsFn = void*(TRT_GUEST_ABI*)(const void*, const void*, void*, u32);
  using DestroyFn = i32(TRT_GUEST_ABI*)(void*);
  using EnumInterfacesFn = i32(TRT_GUEST_ABI*)(void*, void*, const void*, u32, void*);
  using DetailWFn = i32(TRT_GUEST_ABI*)(void*, void*, void*, u32, u32*, void*);
  using OpenIfaceFn = i32(TRT_GUEST_ABI*)(void*, const u16*, u32, void*);
  using IfacePropFn = i32(TRT_GUEST_ABI*)(void*, void*, const void*, u32*,
                                          u8*, u32, u32*, u32);
  auto hid_guid_fn = resolve_fn<HidGuidFn>("hid.dll", "HidD_GetHidGuid");
  auto get_class_devs = resolve_fn<GetClassDevsFn>("setupapi.dll",
                                                   "SetupDiGetClassDevsW");
  auto destroy_list = resolve_fn<DestroyFn>("setupapi.dll",
                                            "SetupDiDestroyDeviceInfoList");
  auto enum_ifaces = resolve_fn<EnumInterfacesFn>("setupapi.dll",
                                                  "SetupDiEnumDeviceInterfaces");
  auto detail_w = resolve_fn<DetailWFn>("setupapi.dll",
                                        "SetupDiGetDeviceInterfaceDetailW");
  auto open_iface = resolve_fn<OpenIfaceFn>("setupapi.dll",
                                            "SetupDiOpenDeviceInterfaceW");
  auto get_iface_prop = resolve_fn<IfacePropFn>(
      "setupapi.dll", "SetupDiGetDeviceInterfacePropertyW");
  check(hid_guid_fn && get_class_devs && destroy_list && enum_ifaces &&
            detail_w && open_iface && get_iface_prop,
        "run416: setupapi interface open/property surface resolves");
  if (hid_guid_fn && get_class_devs && destroy_list && enum_ifaces &&
      detail_w && open_iface && get_iface_prop) {
    u8 hid_guid[16] = {};
    hid_guid_fn(hid_guid);
    void* list = get_class_devs(hid_guid, nullptr, nullptr, 0x12u);
    check(list && list != (void*)-1,
          "run416: SetupDiGetClassDevsW returns a device set");
    if (list && list != (void*)-1) {
      sp_iface_data ifd{};
      ifd.cb_size = sizeof(ifd);
      bool got_iface = enum_ifaces(list, nullptr, hid_guid, 0, &ifd) == 1;
      check(got_iface, "run416: enumerates one HID interface");
      u16 path[512] = {};
      if (got_iface) {
        u32 req = 0;
        u8 detail[1024] = {};
        check(detail_w(list, &ifd, nullptr, 0, &req, nullptr) == 0 &&
                  req > 4,
              "run416: interface detail reports required size");
        *(u32*)detail = 6;  // cbSize for the W variant
        check(detail_w(list, &ifd, detail, req, nullptr, nullptr) == 1,
              "run416: interface detail fills the device path");
        const u16* p = (const u16*)(detail + 4);
        u32 n = 0;
        for (; p[n] && n < 511; ++n) path[n] = p[n];
      }
      sp_iface_data opened{};
      opened.cb_size = sizeof(opened);
      check(open_iface(nullptr, path, 0, &opened) == 0,
            "run416: OpenDeviceInterface invalid set fails");
      check(open_iface(list, path, 0, nullptr) == 0,
            "run416: OpenDeviceInterface null interface data fails");
      u16 bogus[512] = {};
      const char* b = "\\\\?\\HID#VID_FFFF&PID_FFFF#6&9&0&0000#"
                      "{4D1E55B2-F16F-11CF-88CB-001111000030}";
      for (u32 i = 0; b[i] && i < 511; ++i) bogus[i] = (u16)(u8)b[i];
      check(open_iface(list, bogus, 0, &opened) == 0 &&
                trt_GetLastError() == 2,
            "run416: OpenDeviceInterface bogus path -> ERROR_FILE_NOT_FOUND");
      opened = {};
      opened.cb_size = sizeof(opened);
      bool opened_ok = got_iface && open_iface(list, path, 0, &opened) == 1;
      check(opened_ok, "run416: OpenDeviceInterface valid path succeeds");
      if (opened_ok) {
        check(memcmp(opened.guid, hid_guid, 16) == 0 &&
                  (opened.flags & 1u) != 0,
              "run416: OpenDeviceInterface fills HID class GUID + active flag");
        // DEVPKEY_Device_EnumeratorName (SPDRP_ENUMERATOR_NAME + 2 = 24).
        struct propkey_t { u8 fmtid[16]; u32 pid; };
        const propkey_t enums = {
            {0x4e, 0x25, 0x5c, 0xa4, 0x1c, 0xdf, 0xfd, 0x4e, 0x80, 0x20,
             0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0},
            24};
        u32 ptype = 0, required = 0;
        check(get_iface_prop(list, &opened, &enums, &ptype, nullptr, 0,
                             &required, 0) == 0 &&
                  trt_GetLastError() == 122 && required == 8 &&
                  ptype == 0x12,
              "run416: interface property sizing call reports UTF-16 size");
        u8 buf[64] = {};
        check(get_iface_prop(list, &opened, &enums, &ptype, buf, 2,
                             &required, 0) == 0 &&
                  trt_GetLastError() == 122,
              "run416: interface property short buffer -> ERROR_INSUFFICIENT_BUFFER");
        check(get_iface_prop(list, &opened, &enums, &ptype, buf,
                             sizeof(buf), &required, 0) == 1 &&
                  required == 8 && ptype == 0x12 &&
                  buf[0] == 'H' && buf[2] == 'I' && buf[4] == 'D' &&
                  buf[6] == 0,
              "run416: interface property returns DEVPKEY EnumeratorName");
        propkey_t unknown = enums;
        unknown.pid = 0xFFFF;
        check(get_iface_prop(list, &opened, &unknown, &ptype, buf,
                             sizeof(buf), &required, 0) == 0 &&
                  trt_GetLastError() == 1168,
              "run416: unknown interface property key -> ERROR_NOT_FOUND");
        check(get_iface_prop(list, &opened, nullptr, &ptype, buf,
                             sizeof(buf), &required, 0) == 0 &&
                  get_iface_prop(list, nullptr, &enums, &ptype, buf,
                                 sizeof(buf), &required, 0) == 0,
              "run416: interface property null data/key fails");
      }
      destroy_list(list);
    }
  }
}

static void test_run412_avatar_qwave_mf_icu(void) {
  printf("[test_run412] Avatar Legends qwave/MF-stream/icu + ios_base dtor\n");
  trt_bridge_register_sys_extras();
  // MSVCP140 ios_base virtual destructor resolves (Avatar + Rigs surface).
  check(trt_resolve_export("msvcp140.dll", "??1ios_base@std@@UEAA@XZ", 0) != nullptr,
        "run412: MSVCP140 ??1ios_base@std@@UEAA@XZ resolves");
  // qwave QoS handle/flow lifecycle.
  using QosCreateFn = i32(TRT_STDCALL*)(const void*, void**);
  using QosAddFn = i32(TRT_STDCALL*)(void*, u64, const void*, u32, u32, u32*);
  using QosRemoveFn = i32(TRT_STDCALL*)(void*, u64, u32, u32);
  using QosCloseFn = i32(TRT_STDCALL*)(void*);
  auto qos_create = resolve_fn<QosCreateFn>("qwave.dll", "QOSCreateHandle");
  auto qos_add = resolve_fn<QosAddFn>("qwave.dll", "QOSAddSocketToFlow");
  auto qos_remove = resolve_fn<QosRemoveFn>("qwave.dll", "QOSRemoveSocketFromFlow");
  auto qos_close = resolve_fn<QosCloseFn>("qwave.dll", "QOSCloseHandle");
  check(qos_create && qos_add && qos_remove && qos_close,
        "run412: qwave QOSCreate/Add/Remove/Close resolve");
  if (qos_create && qos_add && qos_remove && qos_close) {
    u16 version[2] = {1, 0};
    void* handle = nullptr;
    check(qos_create(version, &handle) == 1 && handle != nullptr,
          "run412: QOSCreateHandle v1 succeeds");
    u32 flow = 0;
    check(qos_add(handle, 0, nullptr, 0, 0, &flow) == 1 && flow != 0,
          "run412: QOSAddSocketToFlow assigns a nonzero flow id");
    check(qos_remove(handle, 0, flow, 0) == 1,
          "run412: QOSRemoveSocketFromFlow succeeds");
    check(qos_close(handle) == 1, "run412: QOSCloseHandle succeeds");
    check(qos_close(handle) == 0, "run412: QOSCloseHandle twice fails");
    check(qos_add(nullptr, 0, nullptr, 0, 0, &flow) == 0,
          "run412: QOSAddSocketToFlow null handle fails");
    check(qos_create(nullptr, &handle) == 0,
          "run412: QOSCreateHandle null version fails");
  }
  // MFCreateMFByteStreamOnStream over a fake guest IStream.
  using MfCreateOnStreamFn = i32(TRT_GUEST_ABI*)(void*, void**);
  auto mf_create = resolve_fn<MfCreateOnStreamFn>(
      "mfplat.dll", "MFCreateMFByteStreamOnStream");
  check(mf_create != nullptr,
        "run412: mfplat!MFCreateMFByteStreamOnStream resolves");
  if (mf_create) {
    void* out = nullptr;
    check(mf_create(nullptr, &out) == (i32)0x80004003u && out == nullptr,
          "run412: MFCreateMFByteStreamOnStream null stream is E_POINTER");
    FakeIStream fake;
    fake.vtbl = g_fake_istream_vtbl;
    const char* payload = "tiramisu-bytestream";
    fake.data.assign(payload, payload + strlen(payload));
    check(mf_create(&fake, &out) == 0 && out != nullptr && fake.ref == 2,
          "run412: MFCreateMFByteStreamOnStream wraps and AddRefs");
    if (out) {
      const void** vt = *(const void***)out;
      using BsLenFn = i32(TRT_GUEST_ABI*)(void*, u64*);
      using BsReadFn = i32(TRT_GUEST_ABI*)(void*, u8*, u32, u32*);
      using BsSeekFn = i32(TRT_GUEST_ABI*)(void*, u32, i64, u32, u64*);
      using BsWriteFn = i32(TRT_GUEST_ABI*)(void*, const u8*, u32, u32*);
      using BsEosFn = i32(TRT_GUEST_ABI*)(void*, int*);
      using BsReleaseFn = u32(TRT_GUEST_ABI*)(void*);
      auto bs_len = (BsLenFn)vt[4];
      auto bs_read = (BsReadFn)vt[9];
      auto bs_write = (BsWriteFn)vt[12];
      auto bs_seek = (BsSeekFn)vt[15];
      auto bs_eos = (BsEosFn)vt[8];
      auto bs_release = (BsReleaseFn)vt[2];
      using BsCapsFn = i32(TRT_GUEST_ABI*)(void*, u32*);
      u32 caps = 0;
      check(((BsCapsFn)vt[3])(out, &caps) == 0 && caps == 0x7u,
            "run412: IMFByteStream caps derived READABLE|WRITABLE|SEEKABLE");
      u64 len = 0;
      check(bs_len(out, &len) == 0 && len == strlen(payload),
            "run412: IMFByteStream GetLength reads IStream Stat cbSize");
      u8 buf[32] = {};
      u32 got = 0;
      check(bs_read(out, buf, 8, &got) == 0 && got == 8 &&
                memcmp(buf, "tiramisu", 8) == 0,
            "run412: IMFByteStream Read calls through to IStream");
      u64 cur = 0;
      check(bs_seek(out, 0, 0, 0, &cur) == 0 && cur == 0,
            "run412: IMFByteStream Seek(begin) rewinds IStream");
      u32 put = 0;
      check(bs_write(out, (const u8*)"TIRAMISU", 8, &put) == 0 && put == 8 &&
                memcmp(fake.data.data(), "TIRAMISU", 8) == 0,
            "run412: IMFByteStream Write calls through to IStream");
      bs_seek(out, 2, 0, 0, &cur);
      int eos = 0;
      check(bs_eos(out, &eos) == 0 && eos == 1,
            "run412: IMFByteStream IsEndOfStream at end");
      bs_release(out);
      check(fake.ref == 1,
            "run412: IMFByteStream Release drops the IStream reference");
    }
  }
  // icu ucal/uenum.
  using UcalOpenFn = void*(TRT_GUEST_ABI*)(const u16*, i32, const char*, i32, i32*);
  using UcalCloseFn = void(TRT_GUEST_ABI*)(void*);
  using UcalSetMillisFn = void(TRT_GUEST_ABI*)(void*, double, i32*);
  using UcalGetFn = i32(TRT_GUEST_ABI*)(const void*, i32, i32*);
  auto ucal_open = resolve_fn<UcalOpenFn>("icu.dll", "ucal_open");
  auto ucal_close = resolve_fn<UcalCloseFn>("icu.dll", "ucal_close");
  auto ucal_set = resolve_fn<UcalSetMillisFn>("icu.dll", "ucal_setMillis");
  auto ucal_get = resolve_fn<UcalGetFn>("icu.dll", "ucal_get");
  check(ucal_open && ucal_close && ucal_set && ucal_get,
        "run412: icu ucal_open/close/setMillis/get resolve");
  if (ucal_open && ucal_close && ucal_set && ucal_get) {
    const u16 utc[] = {'U', 'T', 'C', 0};
    i32 status = 0;
    void* cal = ucal_open(utc, -1, "en_US", 0, &status);
    check(cal != nullptr && status == 0, "run412: ucal_open(UTC) succeeds");
    // 2026-12-25T12:00:00Z, a Friday.
    ucal_set(cal, 1798200000000.0, &status);
    check(status == 0 && ucal_get(cal, 1, &status) == 2026 &&
              ucal_get(cal, 2, &status) == 11 &&
              ucal_get(cal, 5, &status) == 25 &&
              ucal_get(cal, 11, &status) == 12 &&
              ucal_get(cal, 7, &status) == 6 &&
              ucal_get(cal, 6, &status) == 359,
          "run412: ucal_get UTC fields for 2026-12-25T12:00Z");
    status = 0;
    ucal_get(cal, 99, &status);
    check(status == 1, "run412: ucal_get bad field is ILLEGAL_ARGUMENT");
    ucal_close(cal);
  }
  using UcalEnumFn = void*(TRT_GUEST_ABI*)(i32, const char*, const i32*, i32*);
  using UenumCountFn = i32(TRT_GUEST_ABI*)(void*, i32*);
  using UenumUnextFn = const u16*(TRT_GUEST_ABI*)(void*, i32*, i32*);
  using UenumResetFn = void(TRT_GUEST_ABI*)(void*, i32*);
  using UenumCloseFn = void(TRT_GUEST_ABI*)(void*);
  auto ucal_enum = resolve_fn<UcalEnumFn>("icu.dll",
                                          "ucal_openTimeZoneIDEnumeration");
  auto uenum_count = resolve_fn<UenumCountFn>("icu.dll", "uenum_count");
  auto uenum_unext = resolve_fn<UenumUnextFn>("icu.dll", "uenum_unext");
  auto uenum_reset = resolve_fn<UenumResetFn>("icu.dll", "uenum_reset");
  auto uenum_close = resolve_fn<UenumCloseFn>("icu.dll", "uenum_close");
  check(ucal_enum && uenum_count && uenum_unext && uenum_reset && uenum_close,
        "run412: icu timezone enumeration resolves");
  if (ucal_enum && uenum_count && uenum_unext && uenum_reset && uenum_close) {
    i32 status = 0;
    void* e = ucal_enum(0, nullptr, nullptr, &status);
    i32 count = e ? uenum_count(e, &status) : -1;
    i32 len = 0;
    const u16* first = e ? uenum_unext(e, &len, &status) : nullptr;
    check(e && count >= 20 && first && len == 7 && first[0] == 'E',
          "run412: uenum_count/unext yields Etc/UTC first");
    uenum_reset(e, &status);
    const u16* again = uenum_unext(e, &len, &status);
    check(again && len == 7 && again[0] == 'E',
          "run412: uenum_reset rewinds enumeration");
    uenum_close(e);
  }
  using UcalDefaultTzFn = i32(TRT_GUEST_ABI*)(u16*, i32, i32*);
  auto ucal_default = resolve_fn<UcalDefaultTzFn>("icu.dll",
                                                  "ucal_getDefaultTimeZone");
  check(ucal_default != nullptr, "run412: ucal_getDefaultTimeZone resolves");
  if (ucal_default) {
    u16 small[2] = {};
    i32 status = 0;
    i32 need = ucal_default(small, 2, &status);
    check(need >= 2 && status == 15,
          "run412: ucal_getDefaultTimeZone overflow semantics");
  }
}

// Run 422: GHWT_Definitive (game "PC") - PE32 guest, 0.2.71.0, returned
// x86_execution with 0 presents on 48 missing MSVCP80 imports + 5
// os-fallback APIs. Checks: the trap lane has an ABI entry for every name,
// the host table answers the string half, and the lane's string/iostream/
// wchar/wstring state really moves data (plus the five os-fallback calls).
static void test_run422_ghwt_msvcp80(void) {
  const char* all48[] = {
      "?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHD@Z",
      "?flags@ios_base@std@@QBEHXZ",
      "?width@ios_base@std@@QBEHXZ",
      "?length@?$char_traits@D@std@@SAIPBD@Z",
      "??_D?$basic_ostringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEXXZ",
      "?str@?$basic_ostringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBE?AV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@2@XZ",
      "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@H@Z",
      "??$?6DU?$char_traits@D@std@@V?$allocator@D@1@@std@@YAAAV?$basic_ostream@DU?$char_traits@D@std@@@0@AAV10@ABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@1@@0@@Z",
      "??0?$basic_ostringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@H@Z",
      "??_D?$basic_istringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEXXZ",
      "?clear@?$basic_ios@DU?$char_traits@D@std@@@std@@QAEXH_N@Z",
      "??5?$basic_istream@DU?$char_traits@D@std@@@std@@QAEAAV01@AAH@Z",
      "??Bios_base@std@@QBEPAXXZ",
      "??$?5DU?$char_traits@D@std@@V?$allocator@D@1@@std@@YAAAV?$basic_istream@DU?$char_traits@D@std@@@0@AAV10@AAV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@1@@0@@Z",
      "?str@?$basic_istringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEXABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@2@@Z",
      "??0?$basic_istringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@H@Z",
      "??$?MDU?$char_traits@D@std@@V?$allocator@D@1@@std@@YA_NABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@1@@0@0@Z",
      "??A?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEABDI@Z",
      "?swap@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEXAAV12@@Z",
      "?append@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@PBD@Z",
      "?append@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@ABV12@@Z",
      "?size@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIXZ",
      "?find@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIABV12@I@Z",
      "??Y?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV01@D@Z",
      "??Y?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV01@PBD@Z",
      "??4?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV01@PBD@Z",
      "??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@XZ",
      "?find@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIPBDI@Z",
      "??4?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV01@ABV01@@Z",
      "?rfind@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIDI@Z",
      "?resize@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEXI@Z",
      "??A?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAADI@Z",
      "??$?8DU?$char_traits@D@std@@V?$allocator@D@1@@std@@YA_NABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@1@@0@0@Z",
      "?eof@?$char_traits@D@std@@SAHXZ",
      "??4?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAEAAV01@ABV01@@Z",
      "?_Myptr@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@IAEPA_WXZ",
      "??0?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE@ABV01@@Z",
      "?swap@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAEXAAV12@@Z",
      "??$?8_WU?$char_traits@_W@std@@V?$allocator@_W@1@@std@@YA_NABV?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@1@@0@0@Z",
      "?find@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QBEIABV12@I@Z",
      "?erase@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAEAAV12@II@Z",
      "?substr@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QBE?AV12@II@Z",
      "?npos@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@2IB",
      "?find@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QBEIPB_WI@Z",
      "?end@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE?AV?$_String_iterator@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@2@XZ",
      "?begin@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE?AV?$_String_iterator@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@2@XZ",
      "??0?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE@PB_W@Z",
      "?_Lock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEXXZ",
  };
  bool abi_ok = true;
  for (const char* n : all48)
    abi_ok = abi_ok && trt_abi_arg_count("msvcp80", n) >= 0;
  check(abi_ok, "run422 msvcp80 trap-lane ABI entry for all 48 imports");

  // Host table: the string/allocator half (streams stay lane-only, msvcp100
  // precedent). Round-trip through the host structs.
  trt_bridge_register_msvcp80();
  const char* host_names[] = {
      "??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@XZ",
      "??4?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV01@ABV01@@Z",
      "??4?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV01@PBD@Z",
      "?append@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@PBD@Z",
      "?append@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@ABV12@@Z",
      "?size@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIXZ",
      "?find@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIPBDI@Z",
      "?find@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIABV12@I@Z",
      "?rfind@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIDI@Z",
      "?resize@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEXI@Z",
      "?swap@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEXAAV12@@Z",
      "?erase@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@II@Z",
      "??A?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEABDI@Z",
      "??Y?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV01@D@Z",
      "??$?8DU?$char_traits@D@std@@V?$allocator@D@1@@std@@YA_NABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@1@@0@0@Z",
      "??$?MDU?$char_traits@D@std@@V?$allocator@D@1@@std@@YA_NABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@1@@0@0@Z",
      "??0?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE@PB_W@Z",
      "??0?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE@ABV01@@Z",
      "??4?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAEAAV01@ABV01@@Z",
      "?_Myptr@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@IAEPA_WXZ",
      "?swap@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAEXAAV12@@Z",
      "?erase@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAEAAV12@II@Z",
      "?substr@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QBE?AV12@II@Z",
      "?find@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QBEIPB_WI@Z",
      "?begin@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE?AV?$_String_iterator@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@2@XZ",
      "?end@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE?AV?$_String_iterator@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@2@XZ",
      "?length@?$char_traits@D@std@@SAIPBD@Z",
      "?eof@?$char_traits@D@std@@SAHXZ",
  };
  bool host_ok = true;
  for (const char* n : host_names)
    host_ok = host_ok && trt_resolve_export("msvcp80.dll", n, 0) != nullptr;
  check(host_ok, "run422 msvcp80 host string surface resolves");
  const u32* wnpos = (const u32*)trt_resolve_export("msvcp80.dll",
      "?npos@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@2IB", 0);
  check(wnpos && *wnpos == 0xFFFFFFFFu, "run422 msvcp80 wchar npos data export");
  {
    using ctor_t = void* (TRT_GUEST_ABI*)(void*);
    using app_t = void* (TRT_GUEST_ABI*)(void*, const char*);
    using find_t = u32 (TRT_GUEST_ABI*)(const void*, const char*, u32);
    using asg_t = void* (TRT_GUEST_ABI*)(void*, const char*);
    using sz_t = u32 (TRT_GUEST_ABI*)(const void*);
    using at_t = char* (TRT_GUEST_ABI*)(void*, u32);
    using eq_t = int (TRT_GUEST_ABI*)(const void*, const void*);
    using lt_t = int (TRT_GUEST_ABI*)(const void*, const void*);
    using swap_t = void (TRT_GUEST_ABI*)(void*, void*);
    using rfind_t = u32 (TRT_GUEST_ABI*)(const void*, int, u32);
    using erase_t = void* (TRT_GUEST_ABI*)(void*, u32, u32);
    using cstr_t = const char* (TRT_GUEST_ABI*)(const void*);
    using dtor_t = void (TRT_GUEST_ABI*)(void*);
    auto p_ctor = (ctor_t)trt_resolve_export("msvcp80.dll",
        "??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@XZ", 0);
    auto p_app = (app_t)trt_resolve_export("msvcp80.dll",
        "?append@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@PBD@Z", 0);
    auto p_find = (find_t)trt_resolve_export("msvcp80.dll",
        "?find@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIPBDI@Z", 0);
    auto p_assign = (asg_t)trt_resolve_export("msvcp80.dll",
        "??4?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV01@PBD@Z", 0);
    auto p_size = (sz_t)trt_resolve_export("msvcp80.dll",
        "?size@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIXZ", 0);
    auto p_at = (at_t)trt_resolve_export("msvcp80.dll",
        "??A?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEABDI@Z", 0);
    auto p_eq = (eq_t)trt_resolve_export("msvcp80.dll",
        "??$?8DU?$char_traits@D@std@@V?$allocator@D@1@@std@@YA_NABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@1@@0@0@Z", 0);
    auto p_lt = (lt_t)trt_resolve_export("msvcp80.dll",
        "??$?MDU?$char_traits@D@std@@V?$allocator@D@1@@std@@YA_NABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@1@@0@0@Z", 0);
    auto p_swap = (swap_t)trt_resolve_export("msvcp80.dll",
        "?swap@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEXAAV12@@Z", 0);
    auto p_rfind = (rfind_t)trt_resolve_export("msvcp80.dll",
        "?rfind@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIDI@Z", 0);
    auto p_erase = (erase_t)trt_resolve_export("msvcp80.dll",
        "?erase@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@II@Z", 0);
    auto p_cstr = (cstr_t)trt_resolve_export("msvcp80.dll",
        "?c_str@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEPBDXZ", 0);
    auto p_dtor = (dtor_t)trt_resolve_export("msvcp80.dll",
        "??1?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@XZ", 0);
    if (p_ctor && p_app && p_find && p_assign && p_size && p_at && p_eq &&
        p_lt && p_swap && p_rfind && p_erase && p_cstr && p_dtor) {
      alignas(8) u8 a[64] = {}, b[64] = {};
      p_ctor(a);
      p_app(a, "guitar_hero_definitive");  // 22 chars: crosses the 15 SSO edge
      check(p_size(a) == 22 && strcmp(p_cstr(a), "guitar_hero_definitive") == 0,
            "run422 host string ctor+append crosses SSO");
      check(p_find(a, "hero", 0) == 7 && p_find(a, "nope", 0) == 0xFFFFFFFFu,
            "run422 host string find(cstr,pos)");
      check(p_rfind(a, '_', 0xFFFFFFFFu) == 11, "run422 host string rfind(char,npos)");
      check(p_at(a, 0) == p_cstr(a) && *p_at(a, 0) == 'g', "run422 host string operator[]");
      p_assign(b, "x");
      check(p_size(b) == 1 && strcmp(p_cstr(b), "x") == 0,
            "run422 host string assign(cstr)");
      p_swap(a, b);
      check(p_size(a) == 1 && p_size(b) == 22 &&
            strcmp(p_cstr(b), "guitar_hero_definitive") == 0,
            "run422 host string swap exchanges values");
      p_erase(b, 6, 5);
      check(strcmp(p_cstr(b), "guitar_definitive") == 0, "run422 host string erase");
      check(p_eq(b, b) == 1 && p_lt(b, a) == 1 && p_lt(a, b) == 0,
            "run422 host string operator== / operator<");
      p_dtor(a);
      p_dtor(b);
    }
  }

  // Trap lane: the real PE32 path (x86_dispatch_import with guest memory).
  {
    x86_context ctx{};
    x86_cpu_init(&ctx);
    if (x86_mem_commit(&ctx, 0x10000, 0x10000) != 0) {
      check(false, "run422 lane memory");
      x86_cpu_reset(&ctx);
      return;
    }
    ctx.regs.esp = 0x1f000;
    int nargs = -1, caller = -1;
    auto put_a = [&](u32 va, const char* text) {
      memcpy(ctx.mem.base + va, text, strlen(text) + 1);
    };
    auto put_w = [&](u32 va, const char* text) {
      for (int i = 0;; ++i) {
        x86_mem_write16(&ctx, va + 2 * i, (u16)(u8)text[i]);
        if (!text[i]) break;
      }
    };
    auto lane = [&](const char* symbol, u32 self,
                    std::initializer_list<u32> words) {
      ctx.regs.ecx = self;
      int i = 0;
      for (u32 w : words) x86_mem_write32(&ctx, ctx.regs.esp + 4 + 4 * i++, w);
      return x86_dispatch_import(&ctx, -1, "msvcp80", symbol, &nargs,
                                 &caller);
    };
    auto cstr = [&](u32 s) {
      return std::string((const char*)ctx.mem.base +
                         lane("?c_str@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEPBDXZ", s, {}));
    };
    // char basic_string
    const u32 sA = 0x11000, sB = 0x11100, sC = 0x11200, txt = 0x12000;
    put_a(txt, "guitar_hero_definitive");
    put_a(txt + 32, "_ok");
    lane("??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@XZ", sA, {});
    lane("?append@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@PBD@Z", sA, {txt});
    check(lane("?size@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIXZ", sA, {}) == 22,
          "run422 lane string append + size");
    check(lane("?find@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIPBDI@Z", sA, {txt + 7, 0}) == 7,
          "run422 lane find(cstr,pos)");
    const u32 ch0 = lane("??A?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEABDI@Z", sA, {0});
    check(ch0 != 0 && ctx.mem.base[ch0] == 'g',
          "run422 lane const operator[]");
    check(lane("?rfind@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIDI@Z", sA, {(u32)'_', 0xFFFFFFFFu}) == 11,
          "run422 lane rfind(char,npos)");
    lane("??4?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV01@ABV01@@Z", sB, {sA});
    lane("?erase@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@II@Z", sB, {6, 5});
    check(cstr(sB) == "guitar_definitive", "run422 lane erase range");
    check(lane("??$?8DU?$char_traits@D@std@@V?$allocator@D@1@@std@@YA_NABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@1@@0@0@Z", 0, {sA, sB}) == 0,
          "run422 lane operator== sees differing strings");
    lane("??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@XZ", sC, {});
    lane("?append@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@PBD@Z", sC, {txt + 32});
    check(cstr(sC) == "_ok", "run422 lane second string ctor/append");
    // ostringstream << int, << string, then str()
    const u32 oss = 0x11300, strOut = 0x11400;
    lane("??0?$basic_ostringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@H@Z", oss, {0});
    lane("??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@H@Z", oss, {(u32)4242});
    lane("??$?6DU?$char_traits@D@std@@V?$allocator@D@1@@std@@YAAAV?$basic_ostream@DU?$char_traits@D@std@@@0@AAV10@ABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@1@@0@@Z", 0, {oss, sC});
    const u32 got = lane("?str@?$basic_ostringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBE?AV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@2@XZ", oss, {strOut});
    check(got == strOut && cstr(strOut) == "4242_ok",
          "run422 lane ostringstream << int << string then str()");
    lane("?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHD@Z", oss, {(u32)'!'});
    const u32 got2 = lane("?str@?$basic_ostringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBE?AV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@2@XZ", oss, {0x11480});
    check(got2 == 0x11480 && cstr(0x11480) == "4242_ok!",
          "run422 lane sputc reaches the same buffer");
    // istringstream str-set + extract int, failbit past the end, clear()
    const u32 iss = 0x11600, intCell = 0x11700, sNum = 0x11C00;
    put_a(txt + 80, "  4242");
    lane("??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@PBD@Z", sNum, {txt + 80});
    check(lane("?size@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIXZ", sNum, {}) == 6u,
          "run422 lane ctor from cstr keeps the leading spaces");
    lane("??0?$basic_istringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@H@Z", iss, {0});
    lane("?str@?$basic_istringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEXABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@2@@Z", iss, {sNum});
    const u32 rc5 = lane("??5?$basic_istream@DU?$char_traits@D@std@@@std@@QAEAAV01@AAH@Z", iss, {intCell});
    check(rc5 == iss && x86_mem_read32(&ctx, intCell) == 4242u,
          "run422 lane istringstream str-set + extract int");
    check(lane("??Bios_base@std@@QBEPAXXZ", iss, {}) == iss,
          "run422 lane operator void* good after extract");
    lane("??5?$basic_istream@DU?$char_traits@D@std@@@std@@QAEAAV01@AAH@Z", iss, {intCell});
    check(lane("??Bios_base@std@@QBEPAXXZ", iss, {}) == 0,
          "run422 lane operator void* null after failbit");
    lane("?clear@?$basic_ios@DU?$char_traits@D@std@@@std@@QAEXH_N@Z", iss, {0, 0});
    check(lane("??Bios_base@std@@QBEPAXXZ", iss, {}) == iss,
          "run422 lane clear() restores good state");
    check(lane("?width@ios_base@std@@QBEHXZ", iss, {}) == 0 &&
          lane("?flags@ios_base@std@@QBEHXZ", iss, {}) == 0x201u,
          "run422 lane ios_base width/flags readback");
    // wchar basic_string
    const u32 wA = 0x11800, wB = 0x11900, wOut = 0x11A00, itCell = 0x11B00, wtxt = 0x12100;
    put_w(wtxt, "warped_together");
    put_w(wtxt + 40, "together");
    lane("??0?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE@PB_W@Z", wA, {wtxt});
    const u32 wp = lane("?_Myptr@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@IAEPA_WXZ", wA, {});
    check(wp && x86_mem_read16(&ctx, wp) == (u16)'w' &&
          x86_mem_read32(&ctx, wA + 16) == 15u,
          "run422 lane wchar ctor + _Myptr + size");
    check(lane("?find@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QBEIPB_WI@Z", wA, {wtxt + 40, 0}) == 7u,
          "run422 lane wchar find(cstr,pos)");
    lane("??0?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE@ABV01@@Z", wB, {wA});
    check(lane("??$?8_WU?$char_traits@_W@std@@V?$allocator@_W@1@@std@@YA_NABV?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@1@@0@0@Z", 0, {wA, wB}) == 1,
          "run422 lane wchar operator== on copy");
    lane("?swap@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAEXAAV12@@Z", wA, {wB});
    check(lane("??$?8_WU?$char_traits@_W@std@@V?$allocator@_W@1@@std@@YA_NABV?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@1@@0@0@Z", 0, {wA, wB}) == 1 &&
          x86_mem_read32(&ctx, wB + 16) == 15u,
          "run422 lane wchar swap keeps both values");
    const u32 sub = lane("?substr@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QBE?AV12@II@Z", wB, {wOut, 0, 6});
    const u32 wop = lane("?_Myptr@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@IAEPA_WXZ", wOut, {});
    check(sub == wOut && wop && x86_mem_read32(&ctx, wOut + 16) == 6u &&
          x86_mem_read16(&ctx, wop) == (u16)'w',
          "run422 lane wchar substr returns the prefix");
    lane("?erase@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAEAAV12@II@Z", wB, {6, 9});
    check(x86_mem_read32(&ctx, wB + 16) == 6u &&
          x86_mem_read16(&ctx, lane("?_Myptr@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@IAEPA_WXZ", wB, {}) + 10) == (u16)'d',
          "run422 lane wchar erase keeps the prefix");
    // begin/end iterators point at data and data + size*2
    const u32 wBp = lane("?_Myptr@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@IAEPA_WXZ", wB, {});
    lane("?begin@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE?AV?$_String_iterator@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@2@XZ", wB, {itCell});
    const u32 it_b = x86_mem_read32(&ctx, itCell);
    lane("?end@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE?AV?$_String_iterator@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@2@XZ", wB, {itCell});
    const u32 it_e = x86_mem_read32(&ctx, itCell);
    check(it_b == wBp && it_e == wBp + 6u * 2u,
          "run422 lane wchar begin/end iterator displacement");
    x86_cpu_reset(&ctx);
  }

  // The five os-fallback APIs: resolve + real behavior.
  check(trt_resolve_export("shlwapi.dll", "SHDeleteEmptyKeyW", 0) != nullptr &&
        trt_resolve_export("msvcrt.dll", "_aligned_realloc", 0) != nullptr &&
        trt_resolve_export("msvcrt.dll", "_fstati64", 0) != nullptr &&
        trt_resolve_export("msvcrt.dll", "fopen_s", 0) != nullptr &&
        trt_resolve_export("ole32.dll", "OleRun", 0) != nullptr,
        "run422 os-fallback five resolve");
  {
    using am_t = void* (TRT_GUEST_ABI*)(u64, u64);
    using ar_t = void* (TRT_GUEST_ABI*)(void*, u64, u64);
    using af_t = void (TRT_GUEST_ABI*)(void*);
    auto p_am = (am_t)trt_resolve_export("msvcrt.dll", "_aligned_malloc", 0);
    auto p_ar = (ar_t)trt_resolve_export("msvcrt.dll", "_aligned_realloc", 0);
    auto p_af = (af_t)trt_resolve_export("msvcrt.dll", "_aligned_free", 0);
    void* blk = p_am ? p_am(16, 16) : nullptr;
    if (blk && p_ar && p_af) {
      memset(blk, 0x5A, 16);
      void* g = p_ar(blk, 64, 16);
      check(g && ((uintptr_t)g & 15u) == 0 &&
            static_cast<unsigned char*>(g)[0] == 0x5A &&
            static_cast<unsigned char*>(g)[15] == 0x5A,
            "run422 _aligned_realloc grows, keeps alignment and bytes");
      if (g) p_af(g);
    } else {
      check(false, "run422 _aligned_malloc/realloc resolve");
      if (blk && p_af) p_af(blk);
    }
  }
  {
    using fs_t = i32 (TRT_GUEST_ABI*)(i32, void*);
    auto p_fs = (fs_t)trt_resolve_export("msvcrt.dll", "_fstati64", 0);
    u8 stbuf[128] = {};
    check(p_fs && p_fs(9999, stbuf) == -1,
          "run422 _fstati64 bad fd returns -1");
    using orun_t = i32 (TRT_GUEST_ABI*)(void*);
    auto p_orun = (orun_t)trt_resolve_export("ole32.dll", "OleRun", 0);
    check(p_orun && p_orun(nullptr) == (i32)0x80070057u &&
          p_orun((void*)(uintptr_t)0x1234) == (i32)0x80004001u,
          "run422 OleRun is honest E_NOTIMPL (never fake-runs)");
  }
  {
    // SHDeleteEmptyKeyW against an isolated hive: a key with a subkey
    // refuses (ERROR_KEY_HAS_CHILDREN), an empty one is really deleted.
    char hivefile[] = ".telemetry-run422-hive-XXXXXX";
    const int hfd = mkstemp(hivefile);
    if (hfd >= 0) {
      close(hfd);
      u16 hv[64] = {'Z', ':', '\\'};
      for (size_t i = 0; hivefile[i] && i + 3 < 64; ++i) hv[i + 3] = (u8)hivefile[i];
      trt_registry_set_hive_path(hv);
    }
    using create_t = int (TRT_STDCALL*)(u64, const char*, u32, void*, u32, u32,
                                        void*, void**, u32*);
    using close_t = int (TRT_STDCALL*)(u64);
    using del_t = int (TRT_GUEST_ABI*)(void*, const u16*);
    auto p_create = resolve_fn<create_t>("advapi32.dll", "RegCreateKeyExA");
    auto p_close = resolve_fn<close_t>("advapi32.dll", "RegCloseKey");
    auto p_del = resolve_fn<del_t>("shlwapi.dll", "SHDeleteEmptyKeyW");
    check(p_create && p_close && p_del, "run422 SHDeleteEmptyKeyW fixture resolves");
    if (p_create && p_close && p_del) {
      u16 k_parent[64], k_child[64];
      const char* ps = "Software\\TiramisuRun422";
      const char* cs = "Software\\TiramisuRun422\\child";
      u32 i = 0;
      for (; ps[i] && i < 63; ++i) k_parent[i] = (u16)(u8)ps[i];
      k_parent[i] = 0;
      for (i = 0; cs[i] && i < 63; ++i) k_child[i] = (u16)(u8)cs[i];
      k_child[i] = 0;
      void* k = nullptr;
      u32 disp = 0;
      const int rc1 = p_create(0x80000001u, ps, 0, nullptr, 0, 0x20006u, nullptr, &k, &disp);
      check(rc1 == 0 && k != nullptr, "run422 registry fixture parent key");
      if (k) p_close((u64)(uintptr_t)k);
      k = nullptr;
      const int rc2 = p_create(0x80000001u, cs, 0, nullptr, 0, 0x20006u, nullptr, &k, &disp);
      check(rc2 == 0 && k != nullptr, "run422 registry fixture child key");
      if (k) p_close((u64)(uintptr_t)k);
      check(p_del((void*)(uintptr_t)0x80000001u, k_parent) == 1022,
            "run422 SHDeleteEmptyKeyW refuses a key with subkeys");
      check(p_del((void*)(uintptr_t)0x80000001u, k_child) == 0,
            "run422 SHDeleteEmptyKeyW deletes the empty child");
      check(p_del((void*)(uintptr_t)0x80000001u, k_parent) == 0,
            "run422 SHDeleteEmptyKeyW deletes the now-empty parent");
      check(p_del((void*)(uintptr_t)0x80000001u, k_parent) == 2,
            "run422 SHDeleteEmptyKeyW missing key is ERROR_FILE_NOT_FOUND");
    }
  }
}

// Run 423: vccorlib110.dll (WinRT C++/CX runtime) - ilomilo-plus imports all
// 48 of these and returned code19 (x86_execution) with 0 presents. The raise
// paths never return on Windows, so they are NOT exercised here (a call would
// end the test process); every other surface is.
static void test_run423_ilomilo_vccorlib(void) {
  printf("[test_run423] vccorlib110 WinRT C++/CX surface\n");
  trt_bridge_register_vccorlib110();
  const char* names[] = {
      "?__abi_WinRTraiseAccessDeniedException@@YGXXZ",
      "?__abi_WinRTraiseOutOfMemoryException@@YGXXZ",
      "?__abi_WinRTraiseCOMException@@YGXJ@Z",
      "?__abi_WinRTraiseNullReferenceException@@YGXXZ",
      "?__abi_WinRTraiseWrongThreadException@@YGXXZ",
      "?__abi_WinRTraiseOutOfBoundsException@@YGXXZ",
      "?__abi_WinRTraiseDisconnectedException@@YGXXZ",
      "?__abi_WinRTraiseNotImplementedException@@YGXXZ",
      "?__abi_FailFast@@YGXXZ",
      "?__abi_WinRTraiseClassNotRegisteredException@@YGXXZ",
      "??0Object@Platform@@Q$AAA@XZ",
      "??0FailureException@Platform@@Q$AAA@XZ",
      "?AllocateException@Heap@Details@Platform@@SAPAXI@Z",
      "?ReCreateException@Exception@Platform@@SAP$AAV12@H@Z",
      "?CreateException@Exception@Platform@@SAP$AAV12@H@Z",
      "??0Delegate@Platform@@Q$AAA@XZ",
      "?__abi_make_type_id@@YGP$AAVType@Platform@@ABU__abi_type_descriptor@@@Z",
      "??0OutOfMemoryException@Platform@@Q$AAA@XZ",
      "?EventSourceInitialize@Details@Platform@@YGXPAPAX@Z",
      "?EventSourceGetTargetArrayEvent@Details@Platform@@YGPAXPAXI@Z",
      "?CreateValue@Details@Platform@@YGP$AAVObject@2@P$AAVType@2@PBX@Z",
      "?EventSourceUninitialize@Details@Platform@@YGXPAPAX@Z",
      "?GetIBoxVtable@Details@Platform@@YGPAXPAX@Z",
      "?EventSourceGetTargetArray@Details@Platform@@YGPAXPAXPAUEventLock@12@@Z",
      "?EventSourceAdd@Details@Platform@@YG?AVEventRegistrationToken@Foundation@Windows@@PAPAXPAXPAUEventLock@12@@Z",
      "?EventSourceGetTargetArraySize@Details@Platform@@YGIPAX@Z",
      "?EventSourceRemove@Details@Platform@@YGXPAPAXPAUEventLock@12@VEventRegistrationToken@Foundation@Windows@@@Z",
      "?get@Message@Exception@Platform@@Q$AAAP$AAVString@3@XZ",
      "??0DisconnectedException@Platform@@Q$AAA@XZ",
      "??0ChangedStateException@Platform@@Q$AAA@XZ",
      "??0NullReferenceException@Platform@@Q$AAA@XZ",
      "??0OutOfBoundsException@Platform@@Q$AAA@XZ",
      "?ToString@int32@default@@QAAP$AAVString@Platform@@XZ",
      "?ReCreateFromException@Details@Platform@@YGJP$AAVException@2@@Z",
      "?GetIBoxArrayVtable@Details@Platform@@YGPAXPAX@Z",
      "?Allocate@Heap@Details@Platform@@SAPAXI@Z",
      "?Free@Heap@Details@Platform@@SAXPAX@Z",
      "?FreeException@Heap@Details@Platform@@SAXPAX@Z",
      "?__abi_WinRTraiseInvalidCastException@@YGXXZ",
      "?__abi_WinRTraiseOperationCanceledException@@YGXXZ",
      "?GetCmdArguments@Details@Platform@@YAPAPA_WPAH@Z",
      "?__abi_WinRTraiseChangedStateException@@YGXXZ",
      "?__abi_WinRTraiseFailureException@@YGXXZ",
      "?__abi_ObjectToString@__abi_details@@YGP$AAVString@Platform@@P$AAVObject@3@_N@Z",
      "?__abi_cast_String_to_Object@__abi_details@@YGP$AAVObject@Platform@@P$AAVString@2@@Z",
      "?__abi_cast_Object_to_String@__abi_details@@YGP$AAVString@Platform@@_NP$AAVObject@2@@Z",
      "?__abi_WinRTraiseInvalidArgumentException@@YGXXZ",
      "?__abi_WinRTraiseObjectDisposedException@@YGXXZ",
  };
  bool resolved = true, abi = true;
  for (const char* n : names) {
    resolved = resolved && trt_resolve_export("vccorlib110.dll", n, 0) != nullptr;
    abi = abi && trt_abi_arg_count("vccorlib110", n) >= 0;
  }
  check(resolved, "run423 all 48 vccorlib110 imports resolve");
  check(abi, "run423 vccorlib110 trap-lane ABI entry for all 48 imports");

  // Guest heap: real allocation, distinct blocks, free of a live block and of
  // null must not fault.
  using alloc_t = void* (TRT_GUEST_ABI*)(u32);
  using free_t = void (TRT_GUEST_ABI*)(void*);
  auto p_alloc = (alloc_t)trt_resolve_export("vccorlib110.dll",
      "?Allocate@Heap@Details@Platform@@SAPAXI@Z", 0);
  auto p_free = (free_t)trt_resolve_export("vccorlib110.dll",
      "?Free@Heap@Details@Platform@@SAXPAX@Z", 0);
  auto p_alloc_ex = (alloc_t)trt_resolve_export("vccorlib110.dll",
      "?AllocateException@Heap@Details@Platform@@SAPAXI@Z", 0);
  auto p_free_ex = (free_t)trt_resolve_export("vccorlib110.dll",
      "?FreeException@Heap@Details@Platform@@SAXPAX@Z", 0);
  check(p_alloc && p_free && p_alloc_ex && p_free_ex,
        "run423 vccorlib110 Heap pair resolves");
  if (p_alloc && p_free && p_alloc_ex && p_free_ex) {
    void* a = p_alloc(64);
    void* b = p_alloc_ex(16);
    check(a && b && a != b,
          "run423 vccorlib110 Heap::Allocate returns distinct blocks");
    if (a) memset(a, 0x5a, 64);
    p_free(a);
    p_free_ex(b);
    p_free(nullptr);
    p_free_ex(nullptr);
    check(true, "run423 vccorlib110 Heap free round-trip (no fault)");
  }

  // EventSource: initialize/add/size/get/remove/uninitialize.
  using es_init_t = void (TRT_GUEST_ABI*)(void*);
  using es_add_t = i64 (TRT_GUEST_ABI*)(void*, void*, void*);
  using es_rm_t = void (TRT_GUEST_ABI*)(void*, void*, i64);
  using es_size_t = u32 (TRT_GUEST_ABI*)(void*);
  using es_arr_t = void** (TRT_GUEST_ABI*)(void*, void*);
  using es_ev_t = void* (TRT_GUEST_ABI*)(void*, u32);
  auto p_init = (es_init_t)trt_resolve_export("vccorlib110.dll",
      "?EventSourceInitialize@Details@Platform@@YGXPAPAX@Z", 0);
  auto p_uninit = (es_init_t)trt_resolve_export("vccorlib110.dll",
      "?EventSourceUninitialize@Details@Platform@@YGXPAPAX@Z", 0);
  auto p_add = (es_add_t)trt_resolve_export("vccorlib110.dll",
      "?EventSourceAdd@Details@Platform@@YG?AVEventRegistrationToken@Foundation@Windows@@PAPAXPAXPAUEventLock@12@@Z", 0);
  auto p_rm = (es_rm_t)trt_resolve_export("vccorlib110.dll",
      "?EventSourceRemove@Details@Platform@@YGXPAPAXPAUEventLock@12@VEventRegistrationToken@Foundation@Windows@@@Z", 0);
  auto p_size = (es_size_t)trt_resolve_export("vccorlib110.dll",
      "?EventSourceGetTargetArraySize@Details@Platform@@YGIPAX@Z", 0);
  auto p_arr = (es_arr_t)trt_resolve_export("vccorlib110.dll",
      "?EventSourceGetTargetArray@Details@Platform@@YGPAXPAXPAUEventLock@12@@Z", 0);
  auto p_ev = (es_ev_t)trt_resolve_export("vccorlib110.dll",
      "?EventSourceGetTargetArrayEvent@Details@Platform@@YGPAXPAXI@Z", 0);
  if (p_init && p_uninit && p_add && p_rm && p_size && p_arr && p_ev) {
    void* t1 = (void*)(uintptr_t)0x1000;
    void* t2 = (void*)(uintptr_t)0x2000;
    void* slot = nullptr;
    p_init(&slot);
    const i64 tok1 = p_add(&slot, t1, nullptr);
    const i64 tok2 = p_add(&slot, t2, nullptr);
    check(tok1 != 0 && tok2 != 0 && tok1 != tok2,
          "run423 EventSource add hands out unique nonzero tokens");
    check(p_size(&slot) == 2 && p_ev(&slot, 0) == t1 && p_ev(&slot, 1) == t2,
          "run423 EventSource size + target(index)");
    check(p_ev(&slot, 7) == nullptr,
          "run423 EventSource out-of-range index is null");
    void** arr = p_arr(&slot, nullptr);
    check(arr && arr[0] == t1 && arr[1] == t2,
          "run423 EventSource target array lists both targets");
    p_rm(&slot, nullptr, tok1);
    check(p_size(&slot) == 1 && p_ev(&slot, 0) == t2,
          "run423 EventSource remove by token keeps the other target");
    p_uninit(&slot);
    check(p_size(&slot) == 0 && p_arr(&slot, nullptr) == nullptr,
          "run423 EventSource uninitialize clears the table");
  } else {
    check(false, "run423 EventSource surface resolves");
  }

  // Casts: identity for a non-null token; null without throw stays null.
  using s2o_t = void* (TRT_GUEST_ABI*)(void*);
  using o2s_t = void* (TRT_GUEST_ABI*)(int, void*);
  auto p_s2o = (s2o_t)trt_resolve_export("vccorlib110.dll",
      "?__abi_cast_String_to_Object@__abi_details@@YGP$AAVObject@Platform@@P$AAVString@2@@Z", 0);
  auto p_o2s = (o2s_t)trt_resolve_export("vccorlib110.dll",
      "?__abi_cast_Object_to_String@__abi_details@@YGP$AAVString@Platform@@_NP$AAVObject@2@@Z", 0);
  check(p_s2o && p_s2o((void*)(uintptr_t)0x1234) == (void*)(uintptr_t)0x1234,
        "run423 cast_String_to_Object is identity");
  check(p_o2s && p_o2s(0, (void*)(uintptr_t)0x5678) == (void*)(uintptr_t)0x5678 &&
        p_o2s(0, nullptr) == nullptr,
        "run423 cast_Object_to_String identity + null without throw");

  // Exception records carry the HRESULT.
  using ce_t = void* (TRT_GUEST_ABI*)(i32);
  using rf_t = i32 (TRT_GUEST_ABI*)(void*);
  auto p_ce = (ce_t)trt_resolve_export("vccorlib110.dll",
      "?CreateException@Exception@Platform@@SAP$AAV12@H@Z", 0);
  auto p_rf = (rf_t)trt_resolve_export("vccorlib110.dll",
      "?ReCreateFromException@Details@Platform@@YGJP$AAVException@2@@Z", 0);
  if (p_ce && p_rf) {
    void* rec = p_ce((i32)0x80070005u);
    check(rec && p_rf(rec) == (i32)0x80070005u,
          "run423 CreateException + ReCreateFromException HRESULT round-trip");
  }

  // Documented nulls: no Platform::String / Type / boxing model yet.
  using null1_t = void* (TRT_GUEST_ABI*)(void*);
  using null2_t = void* (TRT_GUEST_ABI*)(void*, void*);
  using null3_t = void* (TRT_GUEST_ABI*)(void*, int);
  auto p_msg = (null1_t)trt_resolve_export("vccorlib110.dll",
      "?get@Message@Exception@Platform@@Q$AAAP$AAVString@3@XZ", 0);
  auto p_tostr = (null1_t)trt_resolve_export("vccorlib110.dll",
      "?ToString@int32@default@@QAAP$AAVString@Platform@@XZ", 0);
  auto p_otype = (null3_t)trt_resolve_export("vccorlib110.dll",
      "?__abi_ObjectToString@__abi_details@@YGP$AAVString@Platform@@P$AAVObject@3@_N@Z", 0);
  auto p_typeid = (null1_t)trt_resolve_export("vccorlib110.dll",
      "?__abi_make_type_id@@YGP$AAVType@Platform@@ABU__abi_type_descriptor@@@Z", 0);
  auto p_create_value = (null2_t)trt_resolve_export("vccorlib110.dll",
      "?CreateValue@Details@Platform@@YGP$AAVObject@2@P$AAVType@2@PBX@Z", 0);
  auto p_ibox = (null1_t)trt_resolve_export("vccorlib110.dll",
      "?GetIBoxVtable@Details@Platform@@YGPAXPAX@Z", 0);
  auto p_ibox_arr = (null1_t)trt_resolve_export("vccorlib110.dll",
      "?GetIBoxArrayVtable@Details@Platform@@YGPAXPAX@Z", 0);
  check(p_msg && p_msg(nullptr) == nullptr && p_tostr && p_tostr(nullptr) == nullptr &&
        p_otype && p_otype(nullptr, 0) == nullptr && p_typeid && p_typeid(nullptr) == nullptr &&
        p_create_value && p_create_value(nullptr, nullptr) == nullptr &&
        p_ibox && p_ibox(nullptr) == nullptr && p_ibox_arr && p_ibox_arr(nullptr) == nullptr,
        "run423 documented nulls (String/Type/boxing) return null");

  // Ref-class ctors: side-table record only, `this` back, no field written.
  using ctor_t = void* (TRT_GUEST_ABI*)(void*);
  auto p_obj_ctor = (ctor_t)trt_resolve_export("vccorlib110.dll",
      "??0Object@Platform@@Q$AAA@XZ", 0);
  auto p_exc_ctor = (ctor_t)trt_resolve_export("vccorlib110.dll",
      "??0FailureException@Platform@@Q$AAA@XZ", 0);
  if (p_obj_ctor && p_exc_ctor) {
    alignas(8) u8 obj[32] = {};
    u8 before[32] = {};
    memcpy(before, obj, sizeof(obj));
    const void* self_obj = p_obj_ctor(obj);
    const void* self_exc = p_exc_ctor(obj);
    check(self_obj == obj && self_exc == obj && memcmp(before, obj, sizeof(obj)) == 0,
          "run423 ref-class ctors return this and write no guest fields");
  }

  // Startup: GetCmdArguments must report a real argc>=1.
  using cmd_t = u16** (TRT_GUEST_ABI*)(i32*);
  auto p_cmd = (cmd_t)trt_resolve_export("vccorlib110.dll",
      "?GetCmdArguments@Details@Platform@@YAPAPA_WPAH@Z", 0);
  i32 argc = 0;
  u16** argv = p_cmd ? p_cmd(&argc) : nullptr;
  check(argv && argc >= 1 && argv[0] && argv[0][0] != 0,
        "run423 GetCmdArguments argc>=1 with a wide argv[0]");

  // Trap lane: the real PE32 path (x86_dispatch_import with guest memory).
  {
    x86_context ctx{};
    x86_cpu_init(&ctx);
    if (x86_mem_commit(&ctx, 0x10000, 0x10000) != 0) {
      check(false, "run423 lane memory");
      x86_cpu_reset(&ctx);
      return;
    }
    ctx.regs.esp = 0x1f000;
    int nargs = -1, caller = -1;
    auto lane = [&](const char* symbol, u32 self,
                    std::initializer_list<u32> words) {
      ctx.regs.ecx = self;
      int i = 0;
      for (u32 w : words) x86_mem_write32(&ctx, ctx.regs.esp + 4 + 4 * i++, w);
      return x86_dispatch_import(&ctx, -1, "vccorlib110", symbol, &nargs,
                                 &caller);
    };
    const u32 block = lane("?Allocate@Heap@Details@Platform@@SAPAXI@Z", 0, {32});
    check(block != 0, "run423 lane Heap::Allocate returns guest memory");
    if (block) {
      memcpy(ctx.mem.base + block, "ilomilo", 8);
      lane("?Free@Heap@Details@Platform@@SAXPAX@Z", 0, {block});
      check(lane("?Allocate@Heap@Details@Platform@@SAPAXI@Z", 0, {8}) != 0,
            "run423 lane Heap::Free accepts an Allocate block");
    }
    const u32 src = 0x13000, tgt1 = 0x1A000, tgt2 = 0x1A100;
    const u32 argc_cell = 0x13100;
    lane("?EventSourceInitialize@Details@Platform@@YGXPAPAX@Z", 0, {src});
    const u32 tok_lo = lane("?EventSourceAdd@Details@Platform@@YG?AVEventRegistrationToken@Foundation@Windows@@PAPAXPAXPAUEventLock@12@@Z",
                            0, {src, tgt1, 0});
    const u32 tok_hi = ctx.regs.edx;
    lane("?EventSourceAdd@Details@Platform@@YG?AVEventRegistrationToken@Foundation@Windows@@PAPAXPAXPAUEventLock@12@@Z",
         0, {src, tgt2, 0});
    check(lane("?EventSourceGetTargetArraySize@Details@Platform@@YGIPAX@Z", 0, {src}) == 2,
          "run423 lane EventSource initialize + add + size");
    const u32 arr = lane("?EventSourceGetTargetArray@Details@Platform@@YGPAXPAXPAUEventLock@12@@Z",
                         0, {src, 0});
    check(arr != 0 && x86_mem_read32(&ctx, arr) == tgt1 &&
          x86_mem_read32(&ctx, arr + 4) == tgt2,
          "run423 lane GetTargetArray points at guest-readable targets");
    check(lane("?EventSourceGetTargetArrayEvent@Details@Platform@@YGPAXPAXI@Z", 0, {src, 1}) == tgt2 &&
          lane("?EventSourceGetTargetArrayEvent@Details@Platform@@YGPAXPAXI@Z", 0, {src, 7}) == 0,
          "run423 lane GetTargetArrayEvent index + out-of-range null");
    lane("?EventSourceRemove@Details@Platform@@YGXPAPAXPAUEventLock@12@VEventRegistrationToken@Foundation@Windows@@@Z",
         0, {src, 0, tok_lo, tok_hi});
    check(lane("?EventSourceGetTargetArraySize@Details@Platform@@YGIPAX@Z", 0, {src}) == 1 &&
          lane("?EventSourceGetTargetArrayEvent@Details@Platform@@YGPAXPAXI@Z", 0, {src, 0}) == tgt2,
          "run423 lane EventSource remove by token");
    lane("?EventSourceUninitialize@Details@Platform@@YGXPAPAX@Z", 0, {src});
    check(lane("?EventSourceGetTargetArraySize@Details@Platform@@YGIPAX@Z", 0, {src}) == 0,
          "run423 lane EventSource uninitialize clears the list");
    check(lane("?__abi_cast_String_to_Object@__abi_details@@YGP$AAVObject@Platform@@P$AAVString@2@@Z",
               0, {tgt1}) == tgt1,
          "run423 lane cast_String_to_Object is identity");
    const u32 argv_va = lane("?GetCmdArguments@Details@Platform@@YAPAPA_WPAH@Z",
                             0, {argc_cell});
    check(argv_va != 0 && x86_mem_read32(&ctx, argc_cell) >= 1 &&
          x86_mem_read32(&ctx, argv_va) != 0,
          "run423 lane GetCmdArguments argc>=1 with a guest wide argv[0]");
    x86_cpu_reset(&ctx);
  }
}

// Run 429: CARL (Unity) named WINTRUST catalog enumeration os-fallback on
// 0.2.71.0 (8 launches, exit 127, 0 presents). No catalog admin/context is
// ever issued here, so enumeration must return no catalog and
// info-from-context must fail -- never a fake CATALOG_INFO.
static void test_run429_carl_wintrust(void) {
  printf("[test_run429] CARL wintrust catalog enumeration\n");
  using EnumFn = void*(TRT_GUEST_ABI*)(void*, const u8*, u32, u32, void**);
  using InfoFn = int(TRT_GUEST_ABI*)(void*, void*, u32);
  auto enum_fn = resolve_fn<EnumFn>("wintrust.dll",
                                    "CryptCATAdminEnumCatalogFromHash");
  auto info_fn = resolve_fn<InfoFn>("wintrust.dll",
                                    "CryptCATCatalogInfoFromContext");
  u8 hash[20] = {};
  void* prev = nullptr;
  check(enum_fn && enum_fn(nullptr, hash, 20, 0, &prev) == nullptr,
        "run429 CryptCATAdminEnumCatalogFromHash no catalog (null admin)");
  check(enum_fn &&
            enum_fn((void*)(uintptr_t)0x1234, hash, 20, 0, &prev) == nullptr,
        "run429 CryptCATAdminEnumCatalogFromHash no catalog registered");
  u8 info[64] = {};
  check(info_fn && info_fn(nullptr, info, 0) == 0,
        "run429 CryptCATCatalogInfoFromContext fails, no fake catalog info");
  check(trt_abi_arg_count("wintrust", "CryptCATAdminEnumCatalogFromHash") ==
                5 &&
            trt_abi_arg_count("wintrust", "CryptCATCatalogInfoFromContext") ==
                3,
        "run429 wintrust catalog trap-lane ABI entries");
  check(trt_resolve_export("crypt32.dll", "CryptMsgClose", 0) != nullptr &&
            trt_resolve_export("crypt32.dll", "CryptMsgGetParam", 0) !=
                nullptr,
        "run429 CARL CryptMsgClose/GetParam resolve");
}

int main(int argc, char** argv) {
  unsigned soak_seconds = 0;
  if (argc != 1) {
    char* end = nullptr;
    const unsigned long seconds = argc == 3 ? strtoul(argv[2], &end, 10) : 0;
    if (argc != 3 || strcmp(argv[1], "--pe32-launcher-soak") != 0 ||
        !seconds || !end || *end || seconds > 86400) {
      fprintf(stderr, "usage: %s [--pe32-launcher-soak seconds]\n", argv[0]);
      return 2;
    }
    soak_seconds = (unsigned)seconds;
  }
  trt_backend be{};
  be.alloc = test_alloc;
  be.protect = test_protect;
  be.release = test_release;
  be.log = test_log;
  trt_bridge_boot(&be);
  trt_bridge_register_kernel32();
  trt_bridge_register_user32();
  trt_bridge_register_nvapi();

  test_pe32_launcher(soak_seconds);
  if (soak_seconds) {
    printf("RESULT: %zu passed, %zu failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
  }

  test_oledlg_module();
  test_unity_loader_and_crypto();
  test_pe32_loader_and_crypto_layout();
  test_ldr_get_procedure_address();
  test_batch3_small_sets();
  test_batch67_crt_d3dx();
  test_msi_records();
  test_batch62_bl2_nidhogg();
  test_batch63_pikuniku_gd();
  test_legacy_crt_and_dwm();
  test_volume_space();
  test_vc10_math_and_dde_lifetime();
  test_handles_and_sync();
  test_crt_descriptor_ownership();
  test_shell_settings();
  test_abi_and_pe32_crt();
  test_pe32_ansi_strings();
  test_toolhelp_module_walk();
  test_unity_invalid_handle_and_module_walk();
  test_pe32_ordinal_dispatch();
  test_game_api_resolutions();
  test_geometry_dash_crt();
  test_wineport_crt();
  test_versioned_secure_crt();
  test_versioned_crt_streams();
  test_vcruntime_type_identity();
  test_vcruntime_exception_message();
  test_vc10_exception_imports();
  test_versioned_ci_imports();
  test_versioned_crt_bit_ops();
  test_vc14_numeric_traits();
  test_wineport_msvcp140();
  test_nebula_query_perf();
  test_run20_msvcp140_imports();
  test_run20_concrt_details();
  test_wineport_msvcp120();
  test_wineport_crt_residuals();
  test_wineport_msvcp_cnd();
  test_d3dx10_matrix_math();
  test_delay_import_handle_binding(&be);
  test_ci_image_binding(&be);
  test_forwarded_ordinal_export(&be);
  test_unsorted_export_names(&be);
  test_unknown_handle_proc_and_ldr_logs(&be);
  test_e127_exit_diag_and_mono();
  test_undertale_msvcrt_ci();
  test_system_parameters_info();
  test_create_event_guest_name_translation();
  test_avifil32();

  // LEGO Pirates regression: D3DXSaveSurfaceToFileInMemory + nvapi_QueryInterface
  {
    using SaveSurf_t = i32(TRT_GUEST_ABI*)(void**, u32, void*, const void*, const void*);
    auto save_surf = resolve_fn<SaveSurf_t>("d3dx9_41.dll", "D3DXSaveSurfaceToFileInMemory");
    auto nvapi_qi = resolve_fn<void*(TRT_GUEST_ABI*)(u32)>("nvapi.dll", "nvapi_QueryInterface");
    check(save_surf != nullptr && nvapi_qi != nullptr && nvapi_qi(0x0150e828u) == nullptr,
          "d3dx9_41 D3DXSaveSurfaceToFileInMemory and lowercase nvapi_QueryInterface resolve");
    if (save_surf) {
      void* sentinel = reinterpret_cast<void*>(uintptr_t(0x1234));
      void* buf = sentinel;
      check(save_surf(&buf, 0u, nullptr, nullptr, nullptr) == (i32)0x80070057u &&
                buf == nullptr,
            "D3DXSaveSurfaceToFileInMemory null surface -> E_INVALIDARG");
      check(save_surf(nullptr, 0u, sentinel, nullptr, nullptr) == (i32)0x80070057u,
            "D3DXSaveSurfaceToFileInMemory null ppDestBuf -> E_INVALIDARG");

      const d3d9_hooks prev_hooks = *trt_d3d9_hooks_get();
      d3d9_hooks tmp_hooks{};
      tmp_hooks.present = [](void*) {};
      trt_d3d9_set_hooks(&tmp_hooks);

      auto d3d_create = resolve_fn<void*(TRT_GUEST_ABI*)(u32)>("d3d9.dll", "Direct3DCreate9");
      void* d3d = d3d_create ? d3d_create(32u) : nullptr;
      void* dev = nullptr;
      u32 pp[16] = {64, 64, 21, 1};
      if (d3d) {
        using CreateDev_t = i32(TRT_GUEST_ABI*)(void*, u32, u32, void*, u32, void*, void**);
        auto create_dev = reinterpret_cast<CreateDev_t>((*(void***)d3d)[16]);
        create_dev(d3d, 0u, 1u, nullptr, 0x40u, pp, &dev);
      }
      void* surf = nullptr;
      if (dev) {
        using CreateOff_t = i32(TRT_GUEST_ABI*)(void*, u32, u32, u32, u32, void**, void*);
        auto create_off = reinterpret_cast<CreateOff_t>((*(void***)dev)[36]);
        create_off(dev, 2u, 2u, 21u /*D3DFMT_A8R8G8B8*/, 3u, &surf, nullptr);
      }
      check(surf != nullptr, "bridge OffscreenPlainSurface constructed for D3DXSaveSurfaceToFileInMemory");
      if (surf) {
        using LockSurf_t = i32(TRT_GUEST_ABI*)(void*, void*, const void*, u32);
        using UnlockSurf_t = i32(TRT_GUEST_ABI*)(void*);
        struct { i32 pitch; i32 pad; void* bits; } lr{};
        auto lock_s = reinterpret_cast<LockSurf_t>((*(void***)surf)[13]);
        auto unlock_s = reinterpret_cast<UnlockSurf_t>((*(void***)surf)[14]);
        if (lock_s(surf, &lr, nullptr, 0u) == 0 && lr.bits) {
          auto* row0 = reinterpret_cast<u32*>(lr.bits);
          auto* row1 = reinterpret_cast<u32*>(reinterpret_cast<u8*>(lr.bits) + lr.pitch);
          row0[0] = 0xFFFF0000u; row0[1] = 0xFF00FF00u;
          row1[0] = 0xFF0000FFu; row1[1] = 0xFFFFFFFFu;
          unlock_s(surf);
        }

        buf = nullptr;
        const i32 bmp_hr = save_surf(&buf, 0u /*BMP*/, surf, nullptr, nullptr);
        bool bmp_ok = (bmp_hr == 0 && buf != nullptr);
        if (bmp_ok) {
          void** bvt = *(void***)buf;
          auto get_ptr = reinterpret_cast<void*(TRT_GUEST_ABI*)(void*)>(bvt[3]);
          auto get_sz = reinterpret_cast<u32(TRT_GUEST_ABI*)(void*)>(bvt[4]);
          auto rel_buf = reinterpret_cast<u32(TRT_GUEST_ABI*)(void*)>(bvt[2]);
          const u32 sz = get_sz(buf);
          const u8* px = reinterpret_cast<const u8*>(get_ptr(buf));
          u32 first_bmp_px = 0;
          if (sz >= 70u && px) memcpy(&first_bmp_px, px + 54u, 4);
          bmp_ok = (sz == 70u && px && px[0] == 'B' && px[1] == 'M' &&
                    first_bmp_px == 0xFF0000FFu && rel_buf(buf) == 0u);
        }
        check(bmp_ok, "D3DXSaveSurfaceToFileInMemory encodes 2x2 A8R8G8B8 to valid 70-byte BMP");

        buf = nullptr;
        const i32 dds_hr = save_surf(&buf, 4u /*DDS*/, surf, nullptr, nullptr);
        bool dds_ok = (dds_hr == 0 && buf != nullptr);
        if (dds_ok) {
          void** bvt = *(void***)buf;
          auto get_ptr = reinterpret_cast<void*(TRT_GUEST_ABI*)(void*)>(bvt[3]);
          auto get_sz = reinterpret_cast<u32(TRT_GUEST_ABI*)(void*)>(bvt[4]);
          auto rel_buf = reinterpret_cast<u32(TRT_GUEST_ABI*)(void*)>(bvt[2]);
          const u32 sz = get_sz(buf);
          const u8* px = reinterpret_cast<const u8*>(get_ptr(buf));
          dds_ok = (sz == 144u && px && memcmp(px, "DDS ", 4) == 0 && rel_buf(buf) == 0u);
        }
        check(dds_ok, "D3DXSaveSurfaceToFileInMemory encodes 2x2 A8R8G8B8 to valid 144-byte DDS");

        buf = sentinel;
        check(save_surf(&buf, 3u /*PNG*/, surf, nullptr, nullptr) == (i32)0x80004001u &&
                  buf == nullptr,
              "D3DXSaveSurfaceToFileInMemory unsupported PNG format -> E_NOTIMPL");

        auto rel_obj = reinterpret_cast<u32(TRT_GUEST_ABI*)(void*)>((*(void***)surf)[2]);
        rel_obj(surf);
      }
      if (dev) reinterpret_cast<u32(TRT_GUEST_ABI*)(void*)>((*(void***)dev)[2])(dev);
      if (d3d) reinterpret_cast<u32(TRT_GUEST_ABI*)(void*)>((*(void***)d3d)[2])(d3d);
      trt_d3d9_set_hooks(&prev_hooks);
    }
  }

  // Monaco regression: the last 4 d3dx9_43 + 7 MSVCR100 imports, and the
  // texture-save delegation (SaveTextureToFileInMemory via level-0).
  {
    using SaveTex_t = i32(TRT_GUEST_ABI*)(void**, u32, void*, const void*, const void*);
    auto save_tex = resolve_fn<SaveTex_t>("d3dx9_43.dll", "D3DXSaveTextureToFileInMemory");
    using SaveTexFile_t = i32(TRT_GUEST_ABI*)(const void*, u32, void*, const void*, const void*);
    auto save_tex_file = resolve_fn<SaveTexFile_t>("d3dx9_43.dll", "D3DXSaveTextureToFileW");
    using CreateFx_t = i32(TRT_GUEST_ABI*)(void*, const void*, u32, const void*, const void*, u32, void*, void**, void**);
    auto create_fx = resolve_fn<CreateFx_t>("d3dx9_43.dll", "D3DXCreateEffect");
    using CreateTexExA_t = i32(TRT_GUEST_ABI*)(void*, const char*, u32, u32, u32, u32, u32, u32, u32, u32, u32, void*, void*, void**);
    auto create_tex_exa = resolve_fn<CreateTexExA_t>("d3dx9_43.dll", "D3DXCreateTextureFromFileExA");
    using Except4_t = i32(TRT_GUEST_ABI*)(void*, void*, void*, void*);
    auto except4 = resolve_fn<Except4_t>("msvcr100.dll", "_except_handler4_common");
    check(save_tex != nullptr && save_tex_file != nullptr && create_fx != nullptr &&
              create_tex_exa != nullptr && except4 != nullptr,
          "Monaco d3dx9_43 + msvcr100 imports resolve");
    if (save_tex) {
      void* buf = reinterpret_cast<void*>(uintptr_t(0x1234));
      check(save_tex(&buf, 0u, nullptr, nullptr, nullptr) == (i32)0x80070057u && buf == nullptr,
            "D3DXSaveTextureToFileInMemory null texture -> E_INVALIDARG");
      check(save_tex(nullptr, 0u, reinterpret_cast<void*>(uintptr_t(0x1234)), nullptr, nullptr) == (i32)0x80070057u,
            "D3DXSaveTextureToFileInMemory null ppDestBuf -> E_INVALIDARG");
      // A bare D3DX backend handle (small integer, not a COM object) must
      // fail honestly, never dereference into a host fault.
      buf = reinterpret_cast<void*>(uintptr_t(0x1234));
      check(save_tex(&buf, 0u, reinterpret_cast<void*>(uintptr_t(0x1001)), nullptr, nullptr) == (i32)0x80070057u &&
                buf == nullptr,
            "D3DXSaveTextureToFileInMemory backend handle -> E_INVALIDARG, no host fault");
    }
    if (save_tex_file) {
      check(save_tex_file(nullptr, 0u, nullptr, nullptr, nullptr) == (i32)0x80004001u,
            "D3DXSaveTextureToFileW -> E_NOTIMPL");
    }
    if (create_fx) {
      // d3dx9-full implements D3DXCreateEffect for real; null device/src
      // is D3DERR_INVALIDCALL now, not the old E_NOTIMPL stub answer.
      check(create_fx(nullptr, nullptr, 0u, nullptr, nullptr, 0u, nullptr, nullptr, nullptr) == (i32)0x8876086cu,
            "D3DXCreateEffect null device/src -> D3DERR_INVALIDCALL");
    }
    if (create_tex_exa) {
      void* tex = nullptr;
      check(create_tex_exa(nullptr, nullptr, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, nullptr, nullptr, &tex) == (i32)0x80004001u,
            "D3DXCreateTextureFromFileExA null path -> E_NOTIMPL");
      check(create_tex_exa(nullptr, "no-such-file.dds", 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, nullptr, nullptr, &tex) == (i32)0x80070002u,
            "D3DXCreateTextureFromFileExA missing file -> ERROR_FILE_NOT_FOUND");
    }
    if (except4) {
      check(except4(nullptr, nullptr, nullptr, nullptr) == 0,
            "_except_handler4_common returns ExceptionContinueSearch");
    }

    // End-to-end: a real bridge texture (device CreateTexture, vtable
    // slot 23) saves through its level-0 surface to a valid BMP.
    const d3d9_hooks prev_hooks2 = *trt_d3d9_hooks_get();
    d3d9_hooks tmp_hooks2{};
    tmp_hooks2.present = [](void*) {};
    trt_d3d9_set_hooks(&tmp_hooks2);
    auto d3d_create2 = resolve_fn<void*(TRT_GUEST_ABI*)(u32)>("d3d9.dll", "Direct3DCreate9");
    void* d3d2 = d3d_create2 ? d3d_create2(32u) : nullptr;
    void* dev2 = nullptr;
    u32 pp2[16] = {64, 64, 21, 1};
    if (d3d2) {
      using CreateDev_t = i32(TRT_GUEST_ABI*)(void*, u32, u32, void*, u32, void*, void**);
      auto create_dev2 = reinterpret_cast<CreateDev_t>((*(void***)d3d2)[16]);
      create_dev2(d3d2, 0u, 1u, nullptr, 0x40u, pp2, &dev2);
    }
    void* tex2 = nullptr;
    if (dev2) {
      using CreateTex_t = i32(TRT_GUEST_ABI*)(void*, u32, u32, u32, u32, u32, u32, void**);
      auto create_tex2 = reinterpret_cast<CreateTex_t>((*(void***)dev2)[23]);
      create_tex2(dev2, 2u, 2u, 1u, 0u, 21u /*D3DFMT_A8R8G8B8*/, 0u, &tex2);
    }
    check(tex2 != nullptr, "bridge CreateTexture constructed for D3DXSaveTextureToFileInMemory");
    if (tex2 && save_tex) {
      void* out_buf = nullptr;
      const i32 save_hr = save_tex(&out_buf, 0u /*BMP*/, tex2, nullptr, nullptr);
      bool tex_ok = false;
      if (save_hr == 0 && out_buf) {
        void** ovt = *(void***)out_buf;
        auto o_ptr = reinterpret_cast<void*(TRT_GUEST_ABI*)(void*)>(ovt[3]);
        auto o_sz = reinterpret_cast<u32(TRT_GUEST_ABI*)(void*)>(ovt[4]);
        auto o_rel = reinterpret_cast<u32(TRT_GUEST_ABI*)(void*)>(ovt[2]);
        const u32 osz = o_sz(out_buf);
        const u8* opx = reinterpret_cast<const u8*>(o_ptr(out_buf));
        tex_ok = (osz == 70u && opx && opx[0] == 'B' && opx[1] == 'M' && o_rel(out_buf) == 0u);
      }
      check(tex_ok, "D3DXSaveTextureToFileInMemory saves real 2x2 texture to valid 70-byte BMP");
      auto rel_tex = reinterpret_cast<u32(TRT_GUEST_ABI*)(void*)>((*(void***)tex2)[2]);
      rel_tex(tex2);
    } else {
      check(false, "D3DXSaveTextureToFileInMemory saves real 2x2 texture to valid 70-byte BMP");
    }
    if (dev2) reinterpret_cast<u32(TRT_GUEST_ABI*)(void*)>((*(void***)dev2)[2])(dev2);
    if (d3d2) reinterpret_cast<u32(TRT_GUEST_ABI*)(void*)>((*(void***)d3d2)[2])(d3d2);
    trt_d3d9_set_hooks(&prev_hooks2);
  }


  test_steamclient64_synthesis();
  test_mss64_miles_exports();
  test_vc10_jvm_gap();
  test_vcruntime_destruct_exception_object();
  test_blasphemous_cxx_frame_handler();
  test_blasphemous_issue20_eh_dispatch();
  test_csgo_wsprintf_variadic_arity();
  test_cuphead_watchdog_flag_lifetime();
  test_sorrv52_strftime_high_va();
  test_shadow_warrior_worker_arena_lifetime();
  test_run53_spiderman_imports();
  test_badpe_seh_not_bad_pe();


  test_run54_osrs_imports();
  {
    using GetFacet = u64 (TRT_GUEST_ABI*)(void**,const void*);
    using Lower = char (TRT_GUEST_ABI*)(const void*,char);
    using Norm = float (TRT_GUEST_ABI*)(float,float,float);
    auto get = resolve_fn<GetFacet>("msvcp140.dll","?_Getcat@?$ctype@D@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z");
    auto lower = resolve_fn<Lower>("msvcp140.dll","?tolower@?$ctype@D@std@@QEBADD@Z");
    void* facet = nullptr;
    check(get && lower && get(&facet,nullptr) == 2 && facet &&
          lower(facet,'G') == 'g' && lower(facet,'4') == '4', "PE64 ctype<char> lowercase on runtime facet");
    for (const char* dll : {"msvcp140_2.dll","msvcp140_2_app.dll"}) {
      auto norm = resolve_fn<Norm>(dll,"__std_smf_hypot3f");
      check(norm && norm(3,-4,12) == 13 && norm(0,0,0) == 0 &&
            norm(1e30f,0,0) == 1e30f && norm(0,1e-30f,0) == 1e-30f,
            "MSVCP140_2 three-axis norm avoids intermediate float overflow and underflow");
    }
  }
  test_pe32_graphics_wide_arguments();
  test_pe32_variadic_bridge();
  test_pe32_widechar_def_used();
  test_legacy_dispatch();
  test_pe32_wgl_proc_address();
  test_net_bridges();
  test_run82_icu_imm32();
  test_run86_os_fallback_apis();
  test_run87_unleashed_os_fallback();
  test_run95_hl_tetrio_os_fallback();
  test_run101_shlwapi_strcmp();
  test_run96_outlast();
  test_run102_umineko_omori_undertale();
  test_run105_gmod_tools_user32();
  test_run107_isaac_crt();
  test_run108_geometrydash();
  test_run111_horizon();
  test_run113_portal_coffin();
  test_security_base_nullsleep();
  test_halflife_pe32_guest_string_mem_and_paths();
  test_queued35_patterns();
  test_sweep2_patterns();
  test_sweep3_patterns();
  test_sweep4_patterns();
  test_sweep5_api_remainder();
  test_run374_keyboard_calendar();
  test_run387_tlou_mf_and_portal_surface();
  test_run388_wallpaper_and_tlou_fault_surface();
  test_run389_wallpaper727_and_onyx_libstdcxx();
  test_run390_gta_and_thief_surface();
  test_run391_onyx_libstdcxx_streams();
  test_run392_rigs_msvcp140_and_mugen_modules();
  test_run395_rfactor_backyard_surface();
  test_run397_fontinfo_cexit();
  test_run404_alan_wake_surface();
  test_run408_backyard_wide_msvcp140_and_gdiplus();
  test_run409_webfishing_and_worms_surface();
  test_run412_avatar_qwave_mf_icu();
  test_run413_stickfight_megabonk_ilomilo();
  test_run416_spiderman_console_setupapi();
  test_run422_ghwt_msvcp80();
  test_run423_ilomilo_vccorlib();
  test_run429_carl_wintrust();
  test_wine_crt_posix_msix_lane3();

  printf("RESULT: %zu passed, %zu failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
