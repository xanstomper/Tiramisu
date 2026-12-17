// tests/test_telemetry_fixes.cpp
// Focused gate verifying telemetry-driven crash fixes across PE32/PE64 titles:
//   - kernel32/kernelbase handle validation, threadpool I/O, AppPolicy, named mutex resets
//   - _open_osfhandle safety on synthetic handles
//   - PE32 x87 _CI*, SSE2 _libm_sse2_*, _setjmp3/longjmp, RaiseException SEH,
//     MSVCP140/VCRUNTIME140 mangled ABI + stream/mutex/RTTI, Shlwapi StrFormatKBSize, libcef
//   - Missing exports across mss32, d3dx9_41/42, gdiplus, uxtheme, bthprops, tbs,
//     comctl32, advapi32, user32 DDE/UI, dsound ordinals, winmm, imm32, mfplay, xaudio2_9

#include "../src/trt/trt.h"
#include "../src/trt/x86_cpu.h"

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/mman.h>
#include <sys/statvfs.h>

extern "C" {
int trt_abi_arg_count(const char* module, const char* symbol);
int x86_is_cdecl(const char* module, const char* symbol);
uint32_t x86_dispatch_import(x86_context* ctx, int trap_index,
                             const char* module, const char* symbol,
                             int* out_nargs, int* out_cdecl);
i32 TRT_GUEST_ABI trt_ucrt_open_osfhandle(i64 osf, i32 flags);
void trt_sync_reset_launch_stats(void);
}

static int g_pass = 0;
static int g_fail = 0;

static void check(bool ok, const char* name) {
  if (ok) {
    ++g_pass;
  } else {
    ++g_fail;
    fprintf(stderr, "FAIL: %s\n", name);
  }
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
static void test_log(const char*) {}

template <typename Fn>
static Fn resolve_fn(const char* mod, const char* sym) {
  return reinterpret_cast<Fn>(trt_resolve_module(nullptr, mod, sym, 0));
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
    u32 pid = 0;
    fn_gwtpid((void*)(uintptr_t)0x1234, &pid);
    check(pid == fn_pid(), "GetWindowThreadProcessId returns guest PID");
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
}

static void test_abi_and_pe32_crt() {
  check(trt_abi_arg_count("msvcrt.dll", "_CIpow") == 0 &&
            x86_is_cdecl("msvcrt.dll", "_CIpow") == 1,
        "_CIpow ABI");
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
  check(trt_abi_arg_count("mss32.dll", "_AIL_sample_buffer_info@20") == 5 &&
            x86_is_cdecl("mss32.dll", "_AIL_sample_buffer_info@20") == 0,
        "mss32 @20 stdcall ABI");
  check(trt_abi_arg_count("shlwapi.dll", "StrFormatKBSizeA") == 4,
        "StrFormatKBSizeA PE32 64-bit arg ABI");

  // Exercise live x86_dispatch_import paths on a guest context.
  x86_context ctx;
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

  x86_mem_free(&ctx);
}

static void test_game_api_resolutions() {
  struct mod_sym { const char* mod; const char* sym; };
  static const mod_sym k_must_resolve[] = {
      {"mss32.dll", "_AIL_mem_alloc_lock@4"},
      {"mss32.dll", "_AIL_sample_buffer_ready@4"},
      {"mss32.dll", "_AIL_init_sample@12"},
      {"mss32.dll", "_AIL_set_sample_channel_levels@12"},
      {"mss32.dll", "_AIL_sample_buffer_info@20"},
      {"d3dx9_42.dll", "D3DXMatrixTranslation"},
      {"d3dx9_42.dll", "D3DXVec3TransformCoord"},
      {"d3dx9_42.dll", "D3DXCreateMatrixStack"},
      {"d3dx9_41.dll", "D3DXMatrixPerspectiveRH"},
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
      {"SHLWAPI.dll", "StrFormatKBSizeA"},
      {"WINSPOOL.DRV", "GetJobA"},
      {"IMM32.dll", "ImmIsUIMessageA"},
      {"MFPlay.DLL", "MFPCreateMediaPlayer"},
      {"steam_api64.dll", "SteamInternal_GameServer_Init_V2"},
      {"steam_api64.dll", "SteamGameServer_GetIPCCallCount"},
      {"libcef.dll", "cef_execute_process"},
      {"libcef.dll", "cef_string_utf8_to_utf16"},
      {"xaudio2_9.dll", "CreateAudioReverb"},
  };
  for (const auto& ms : k_must_resolve) {
    char lbl[128];
    snprintf(lbl, sizeof(lbl), "resolve %s!%s", ms.mod, ms.sym);
    check(trt_resolve_module(nullptr, ms.mod, ms.sym, 0) != nullptr, lbl);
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

int main() {
  trt_backend be{};
  be.alloc = test_alloc;
  be.protect = test_protect;
  be.release = test_release;
  be.log = test_log;
  trt_bridge_boot(&be);
  trt_bridge_register_kernel32();
  trt_bridge_register_user32();

  test_legacy_crt_and_dwm();
  test_volume_space();
  test_vc10_math_and_dde_lifetime();
  test_handles_and_sync();
  test_abi_and_pe32_crt();
  test_game_api_resolutions();

  printf("RESULT: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
