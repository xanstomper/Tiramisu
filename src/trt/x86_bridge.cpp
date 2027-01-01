// tiramisu/src/trt/x86_bridge.cpp
// 32-bit → 64-bit bridge thunking for x86 guest execution.
//
// When a 32-bit guest calls an imported function (via CALL [IAT]),
// this layer intercepts the call, reads arguments from the 32-bit stack,
// invokes the corresponding 64-bit Tiramisu bridge function, and
// writes the 32-bit result back to EAX.
#include "x86_cpu.h"
#include "apiset.h"
#include "bridge_crypt32.h"
#include "bridge_ntdll.h"
#include "bridge_ws2.h"
#include "trt.h"
#include "bridge_msvcrt.h"
#include "bridge_opengl32.h"
#include "images.h"
#include "pe.h"
#include "pe_exports.h"
#include "pe32_crt_intrinsics.h"
#include "pe32_legacy.h"
#include "pe32_vc10_exception.h"
#include "dynamic_api.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <new>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#endif

// MSVC has no POSIX strcasecmp/strncasecmp; map to the _stricmp family.
#if defined(_WIN32) && !defined(strcasecmp)
#define strcasecmp _stricmp
#define strncasecmp _strnicmp
#endif

extern "C" const char* TRT_STDCALL trt_GetCommandLineA(void);
extern "C" const u16* TRT_STDCALL trt_GetCommandLineW(void);
extern "C" u32 TRT_STDCALL trt_GetLastError(void);

// Registry of bridge functions: maps (module, symbol) -> function pointer
struct bridge_entry {
    const char* module;
    const char* symbol;
    void* fn;  // 64-bit function pointer
};

// Module-table resolver (defined in module_table.cpp). The 32-bit bridge
// resolves imports through the same table the 64-bit loader uses, so a symbol
// implemented for 64-bit guests is reachable from 32-bit ones too.
extern "C" void* trt_resolve_symbol(const char* module, const char* symbol) {
    return trt_resolve_module(nullptr, module, symbol, 0);
}

static int lookup_arg_count(const char* module, const char* symbol);
static int lookup_cdecl(const char* module, const char* symbol);
static int mod_eq(const char* a, const char* b);
static int sym_eq(const char* a, const char* b);
static bool x86_kernel_module(const char* module);
static bool x86_ansi_crt(const char* module);
static void x86_raise_guest_or_halt(x86_context* ctx, uint32_t code, uint32_t flags,
                                    uint32_t nparams, const uint32_t* params,
                                    const char* why);
static bool x86_nt_span(x86_context* ctx, u32 address, u32 count);
static bool x86_process_text(x86_context* ctx, u32 va, bool wide, bool environment);
extern "C" int trt_toolhelp_module32_x86(u32 snapshot, void* entry, bool wide, bool first);
static uint32_t lookup_ptr_mask(x86_context* ctx, const char* module,
                                const char* symbol, const uint32_t* args,
                                int nargs);

struct x86_sync_name_spec {
    const char* symbol;
    int name_arg;
    uint32_t ptr_mask;
    bool wide;
};

// Named-sync APIs share one table so both guest-pointer translation and
// guest-string validation agree on which slots are pointers and which slot
// carries the optional object name.
static const x86_sync_name_spec* lookup_sync_name_spec(const char* module,
                                                       const char* symbol) {
    if (!symbol || !x86_kernel_module(module)) return nullptr;
    static const x86_sync_name_spec k_specs[] = {
        {"CreateEventA", 3, 0x9u, false},
        {"CreateEventW", 3, 0x9u, true},
        {"OpenEventA", 2, 0x4u, false},
        {"OpenEventW", 2, 0x4u, true},
        {"CreateMutexA", 2, 0x5u, false},
        {"CreateMutexW", 2, 0x5u, true},
        {"OpenMutexA", 2, 0x4u, false},
        {"OpenMutexW", 2, 0x4u, true},
        {"CreateSemaphoreA", 3, 0x9u, false},
        {"CreateSemaphoreW", 3, 0x9u, true},
        {"OpenSemaphoreA", 2, 0x4u, false},
        {"OpenSemaphoreW", 2, 0x4u, true},
        {"CreateEventExA", 1, 0x3u, false},
        {"CreateEventExW", 1, 0x3u, true},
        {"CreateSemaphoreExA", 3, 0x9u, false},
        {"CreateSemaphoreExW", 3, 0x9u, true},
        {"CreateWaitableTimerExA", 1, 0x3u, false},
        {"CreateWaitableTimerExW", 1, 0x3u, true},
    };
    for (const auto& s : k_specs) {
        if (sym_eq(symbol, s.symbol)) return &s;
    }
    return nullptr;
}

// Every bridge in the trap tables is declared TRT_STDCALL, which on clang/x64
// is __attribute__((ms_abi)): arguments live in RCX/RDX/R8/R9 and the caller
// must reserve the 32-byte shadow space. Calling one through a plain SysV
// `(...)` pointer delivers args in RDI/RSI/RDX, so the callee reads whatever
// the previous guest code left in RCX. (Seen live: OpenTTD's
// QueryPerformanceCounter received a leftover code address as its out pointer
// and stored through it.) The call site therefore has to use the same ABI.
#if defined(__x86_64__) && defined(__clang__)
#  define TRT_BRIDGE_ABI __attribute__((ms_abi))
#else
#  define TRT_BRIDGE_ABI
#endif

typedef uint64_t (TRT_BRIDGE_ABI *x86_generic_bridge_fn)(...);

#if defined(_WIN32)
static int x86_bridge_seh_filter(EXCEPTION_POINTERS* ep, uint32_t* code_out,
                                 uint32_t* op_out, uint64_t* addr_out) {
    if (!ep || !ep->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION:
        case EXCEPTION_IN_PAGE_ERROR:
        case EXCEPTION_INT_DIVIDE_BY_ZERO:
        case EXCEPTION_INT_OVERFLOW:
        case EXCEPTION_ILLEGAL_INSTRUCTION:
        case EXCEPTION_PRIV_INSTRUCTION:
        case EXCEPTION_DATATYPE_MISALIGNMENT:
            if (code_out) *code_out = (uint32_t)code;
            if ((code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR) &&
                ep->ExceptionRecord->NumberParameters >= 2) {
                if (op_out) *op_out = (uint32_t)ep->ExceptionRecord->ExceptionInformation[0];
                if (addr_out) *addr_out = (uint64_t)ep->ExceptionRecord->ExceptionInformation[1];
            } else {
                if (op_out) *op_out = 0;
                if (addr_out) *addr_out = (uint64_t)(uintptr_t)ep->ExceptionRecord->ExceptionAddress;
            }
            return EXCEPTION_EXECUTE_HANDLER;
        default:
            return EXCEPTION_CONTINUE_SEARCH;
    }
}

static bool x86_invoke_bridge_seh(x86_generic_bridge_fn gfn, int ncall,
                                  const uint64_t* a, uint64_t* r_out,
                                  uint32_t* code_out, uint32_t* op_out,
                                  uint64_t* addr_out) {
    __try {
        uint64_t r = 0;
        switch (ncall) {
            case 0: r = gfn(); break;
            case 1: r = gfn(a[0]); break;
            case 2: r = gfn(a[0], a[1]); break;
            case 3: r = gfn(a[0], a[1], a[2]); break;
            case 4: r = gfn(a[0], a[1], a[2], a[3]); break;
            case 5: r = gfn(a[0], a[1], a[2], a[3], a[4]); break;
            case 6: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5]); break;
            case 7: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6]); break;
            case 8: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]); break;
            case 9: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8]); break;
            case 10: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9]); break;
            case 11: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10]); break;
            case 12: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11]); break;
            case 13: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12]); break;
            case 14: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13]); break;
            case 15: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14]); break;
            case 16: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15]); break;
            case 17: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15], a[16]); break;
            case 18: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15], a[16], a[17]); break;
            case 19: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15], a[16], a[17], a[18]); break;
            case 20: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15], a[16], a[17], a[18], a[19]); break;
            case 21: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15], a[16], a[17], a[18], a[19], a[20]); break;
            case 22: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15], a[16], a[17], a[18], a[19], a[20], a[21]); break;
            case 23: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15], a[16], a[17], a[18], a[19], a[20], a[21], a[22]); break;
            case 24: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15], a[16], a[17], a[18], a[19], a[20], a[21], a[22], a[23]); break;
            default: break;
        }
        *r_out = r;
        return true;
    } __except (x86_bridge_seh_filter(GetExceptionInformation(), code_out, op_out, addr_out)) {
        return false;
    }
}
#endif

// Call an already-resolved 64-bit bridge function with 32-bit arguments.
static unsigned lookup_wide_mask(const char* module, const char* symbol);
static u32 x86_static_gl_string(x86_context* ctx, const char* text);

// These OpenGL 1.x commands have only GLdouble parameters and return void.
// The generic wide-integer path would pass their bit patterns in GPRs.
static bool gl_double_command(const char* symbol) {
    static const char* const names[] = {
        "glClearDepth", "glColor3d", "glColor4d", "glDepthRange",
        "glFrustum", "glIndexd", "glNormal3d", "glOrtho",
        "glRasterPos2d", "glRasterPos3d", "glRasterPos4d", "glRotated",
        "glScaled", "glTexCoord2d", "glTranslated", "glVertex2d",
        "glVertex3d", "glVertex4d", "glTexCoord1d", "glTexCoord3d", "glTexCoord4d",
    };
    for (const char* name : names) if (sym_eq(name, symbol)) return true;
    return false;
}

static void call_gl_doubles(void* fn, const uint32_t* words, int slots) {
    if (slots < 2 || slots > 12 || slots % 2) return;
    double d[6]{};
    memcpy(d, words, slots * sizeof(uint32_t));
    switch (slots / 2) {
        case 1: reinterpret_cast<void (TRT_BRIDGE_ABI *)(double)>(fn)(d[0]); break;
        case 2: reinterpret_cast<void (TRT_BRIDGE_ABI *)(double, double)>(fn)(d[0], d[1]); break;
        case 3: reinterpret_cast<void (TRT_BRIDGE_ABI *)(double, double, double)>(fn)(d[0], d[1], d[2]); break;
        case 4: reinterpret_cast<void (TRT_BRIDGE_ABI *)(double, double, double, double)>(fn)(d[0], d[1], d[2], d[3]); break;
        case 6: reinterpret_cast<void (TRT_BRIDGE_ABI *)(double, double, double, double, double, double)>(fn)(d[0], d[1], d[2], d[3], d[4], d[5]); break;
    }
}

// Registry return slots are DWORDs in PE32. Never give a guest HKEY*
// directly to a PE64 routine that writes a pointer-sized handle.
template<class Ch>
static u32 reg_key32(x86_context* ctx, void* fn, const char* symbol, const u32* a) {
    auto ptr = [&](u32 va) -> void* { return va ? ctx->mem.base + va : nullptr; };
    auto span = [&](u32 va, u32 bytes) { return x86_nt_span(ctx, va, bytes); };
    if (!ctx->mem.base) return 87;
    if (sym_eq(symbol,"RegEnumKeyExW") || sym_eq(symbol,"RegEnumKeyExA")) {
        if (a[4] || !span(a[3],4) || !a[2] || (a[5] && !a[6]) ||
            (a[6] && !span(a[6],4)) || (a[7] && !span(a[7],8))) return 87;
        u32 n = x86_mem_read32(ctx,a[3]);
        u32 nc = a[6] ? x86_mem_read32(ctx,a[6]) : 0;
        // Virtual hive names are at most 255 characters, plus terminator.
        const u32 limit = n > 256 ? 256 : n;
        if ((limit && !span(a[2],limit*sizeof(Ch))) || (a[5] && nc && !span(a[5],sizeof(Ch)))) return 87;
        using Enum = int (TRT_BRIDGE_ABI*)(u64,u32,Ch*,u32*,u32*,Ch*,u32*,void*);
        u32 rc = reinterpret_cast<Enum>(fn)(a[0],a[1],(Ch*)ptr(a[2]),&n,nullptr,
                                             (Ch*)ptr(a[5]),a[6] ? &nc : nullptr,ptr(a[7]));
        if (!rc) {
            x86_mem_write32(ctx,a[3],n);
            if (a[6]) x86_mem_write32(ctx,a[6],nc);
        }
        return rc;
    }
    const bool create = sym_eq(symbol,"RegCreateKeyExW") || sym_eq(symbol,"RegCreateKeyExA");
    const u32 output = a[create ? 7 : 4];
    if (!span(output,4) || !x86_process_text(ctx,a[1],sizeof(Ch)==2,false)) return 87;
    void* key = nullptr;
    int rc;
    if (create) {
        if (a[6]) return 50;  // SECURITY_ATTRIBUTES is not supported by the hive.
        if (a[8] && !span(a[8],4)) return 87;
        u32 disposition = 0;
        using Create = int (TRT_BRIDGE_ABI*)(u64,const Ch*,u32,void*,u32,u32,void*,void**,u32*);
        rc = reinterpret_cast<Create>(fn)(a[0],(const Ch*)ptr(a[1]),a[2],nullptr,
                                          a[4],a[5],nullptr,&key,&disposition);
        if (!rc && a[8]) x86_mem_write32(ctx,a[8],disposition);
    } else {
        using Open = int (TRT_BRIDGE_ABI*)(u64,const Ch*,u32,u32,void**);
        rc = reinterpret_cast<Open>(fn)(a[0],(const Ch*)ptr(a[1]),a[2],a[3],&key);
    }
    if (!rc) x86_mem_write32(ctx,output,(u32)(uintptr_t)key);
    return rc;
}

// ---- x86 variadic bridge calls (wsprintf / printf family) ----
// The arity tables list only the NAMED arguments of a variadic bridge
// (wsprintfW=2, sprintf=2, printf=1), so the generic call below used to
// invoke the 64-bit bridge with exactly those and the formatter's va_list
// read register/stack garbage: the first %s dereferenced a garbage host
// pointer (15 queued host faults: CurseForge/SteamSetup wsprintfW,
// Half-Life wsprintfA). The fix expands the guest variadic arguments the
// same way the versioned-CRT special lane does (x86_crt_expand_va):
// parse the format string in guest memory, read each variadic argument
// at its true x86 width (4-byte slots, 8 for double / 64-bit integers),
// translate %s/%S guest pointers into the arena, and pass fixed +
// counted arguments to the ms_abi bridge, whose va_arg then reads the
// slots in order. The v* forms take a guest va_list pointer to 4-byte
// guest slots while the bridge expects a host array of 8-byte slots, so
// the arglist is expanded into a host array and its address substituted.
// Conversion consumption mirrors the bridge formatters exactly
// (trt_crt_format_va / format_ms_ws_impl consume nothing for an unknown
// specifier, %a or %n; ws_wformat_impl consumes one slot for every
// specifier) so the argument order can never drift from what the
// formatter reads. %p passes the raw guest VA: the formatter prints it
// and never dereferences it, so the guest sees its own address.
enum x86_var_fmt_kind { X86_VAR_NARROW, X86_VAR_WIDE, X86_VAR_WSPRINTF_W };
struct x86_variadic_spec {
    const char* symbol;
    int fixed;              // named arguments before the variadic tail
    int fmt_arg;            // index of the format string argument
    int va_arg;             // index of guest va_list, -1 for a true ...
    uint32_t fixed_ptr_mask;  // fixed args that are guest pointers
    int file_arg;           // FILE* arg index (heuristic translation), -1
    x86_var_fmt_kind kind;
    bool user32;            // module gate: user32 vs the CRT family
};
static const x86_variadic_spec* x86_variadic_lookup(const char* module,
                                                    const char* symbol) {
    if (!module || !symbol) return nullptr;
    static const x86_variadic_spec k_specs[] = {
        {"wsprintfA",    2, 1, -1, 0x3, -1, X86_VAR_NARROW,     true},
        {"wsprintfW",    2, 1, -1, 0x3, -1, X86_VAR_WSPRINTF_W, true},
        {"wvsprintfA",   3, 1,  2, 0x3, -1, X86_VAR_NARROW,     true},
        {"wvsprintfW",   3, 1,  2, 0x3, -1, X86_VAR_WSPRINTF_W, true},
        {"printf",       1, 0, -1, 0x1, -1, X86_VAR_NARROW,     false},
        {"fprintf",      2, 1, -1, 0x2,  0, X86_VAR_NARROW,     false},
        {"sprintf",      2, 1, -1, 0x3, -1, X86_VAR_NARROW,     false},
        {"sprintf_s",    3, 2, -1, 0x5, -1, X86_VAR_NARROW,     false},
        {"snprintf",     3, 2, -1, 0x5, -1, X86_VAR_NARROW,     false},
        {"_snprintf",    3, 2, -1, 0x5, -1, X86_VAR_NARROW,     false},
        {"_snprintf_s",  4, 3, -1, 0x9, -1, X86_VAR_NARROW,     false},
        {"wprintf",      1, 0, -1, 0x1, -1, X86_VAR_WIDE,       false},
        {"fwprintf",     2, 1, -1, 0x2,  0, X86_VAR_WIDE,       false},
        {"swprintf",     3, 2, -1, 0x5, -1, X86_VAR_WIDE,       false},
        {"swprintf_s",   3, 2, -1, 0x5, -1, X86_VAR_WIDE,       false},
        {"_snwprintf",   3, 2, -1, 0x5, -1, X86_VAR_WIDE,       false},
        {"_snwprintf_s", 4, 3, -1, 0x9, -1, X86_VAR_WIDE,       false},
        {"vfprintf",     3, 1,  2, 0x2,  0, X86_VAR_NARROW,     false},
        {"vsprintf",     3, 1,  2, 0x3, -1, X86_VAR_NARROW,     false},
        {"vsprintf_s",   4, 2,  3, 0x5, -1, X86_VAR_NARROW,     false},
        {"vsnprintf",    4, 2,  3, 0x5, -1, X86_VAR_NARROW,     false},
        {"_vsnprintf",   4, 2,  3, 0x5, -1, X86_VAR_NARROW,     false},
        {"_vsnprintf_s", 5, 3,  4, 0x9, -1, X86_VAR_NARROW,     false},
        {"_vscprintf",   2, 0,  1, 0x1, -1, X86_VAR_NARROW,     false},
        {"vswprintf",    4, 2,  3, 0x5, -1, X86_VAR_WIDE,       false},
        {"_vsnwprintf",  4, 2,  3, 0x5, -1, X86_VAR_WIDE,       false},
        {"_vsnwprintf_s",5, 3,  4, 0x9, -1, X86_VAR_WIDE,       false},
        {"_vscwprintf",  2, 0,  1, 0x1, -1, X86_VAR_WIDE,       false},
    };
    for (const auto& spec : k_specs) {
        if (!sym_eq(symbol, spec.symbol)) continue;
        if (spec.user32) return mod_eq(module, "user32") ? &spec : nullptr;
        // msvcr100/120 never reach the generic call for these symbols
        // (special lane / refused host CRT); the other CRTs do.
        if (x86_ansi_crt(module) && !mod_eq(module, "msvcr100") &&
            !mod_eq(module, "msvcr120"))
            return &spec;
        return nullptr;
    }
    return nullptr;
}

struct x86_variadic_plan {
    int ncall = 0;
    uint64_t host_args[24] = {0};
    uint64_t va_slots[16] = {0};  // expanded variadic args (v* arglist)
};

// Expand one variadic bridge call. Returns false when the symbol is not
// a known variadic bridge or the format/arglist pointer is null (the
// bridge itself then reports the error through the old path). args[]
// holds the guest stack slots; a true ... tail is read from the guest
// stack at esp+4+fixed*4, the same assumption the special CRT lane's
// fprintf handler makes.
static bool x86_plan_variadic(x86_context* ctx, const char* module,
                              const char* symbol, const uint32_t* args,
                              x86_variadic_plan* plan) {
    const x86_variadic_spec* spec = x86_variadic_lookup(module, symbol);
    if (!spec || !ctx->mem.base) return false;
    const uint32_t fmt_va = args[spec->fmt_arg];
    if (!fmt_va || (uint64_t)fmt_va + 16384 > 0x100000000ull) return false;
    uint32_t cur;
    if (spec->va_arg >= 0) {
        cur = args[spec->va_arg];
        if (!cur) return false;
    } else {
        cur = ctx->regs.esp + 4 + (uint32_t)spec->fixed * 4;
    }
    const bool wide_fmt = spec->kind != X86_VAR_NARROW;
    auto fmt_at = [&](int i) -> int {
        if (i >= 8192) return 0;  // malformed format: stop counting here
        return wide_fmt ? x86_mem_read16(ctx, fmt_va + 2u * (uint32_t)i)
                        : x86_mem_read8(ctx, fmt_va + (uint32_t)i);
    };
    int nvar = 0;
    auto push = [&](uint64_t v) {
        if (nvar < 16) plan->va_slots[nvar] = v;
        ++nvar;
    };
    auto read32 = [&]() -> uint32_t {
        uint32_t v = x86_mem_read32(ctx, cur);
        cur += 4;
        return v;
    };
    auto read64 = [&]() -> uint64_t {
        uint64_t lo = read32();
        return lo | ((uint64_t)read32() << 32);
    };
    for (int i = 0;;) {
        int c = fmt_at(i);
        if (!c) break;
        ++i;
        if (c != '%') continue;
        c = fmt_at(i);
        if (c == '%') { ++i; continue; }
        if (!c) break;  // trailing '%': formatter stops, consumes nothing
        while (c == '-' || c == '+' || c == ' ' || c == '#' || c == '0')
            c = fmt_at(++i);
        bool width_star = false, prec_star = false;
        if (c == '*') { width_star = true; c = fmt_at(++i); }
        else while (c >= '0' && c <= '9') c = fmt_at(++i);
        if (c == '.') {
            c = fmt_at(++i);
            if (c == '*') { prec_star = true; c = fmt_at(++i); }
            else while (c >= '0' && c <= '9') c = fmt_at(++i);
        }
        bool is64 = false;
        if (c == 'I' && fmt_at(i + 1) == '6' && fmt_at(i + 2) == '4') {
            is64 = true; i += 3;
        } else if (c == 'I' && fmt_at(i + 1) == '3' && fmt_at(i + 2) == '2') {
            i += 3;
        } else if (c == 'l' && fmt_at(i + 1) == 'l') {
            is64 = true; i += 2;
        } else if (c == 'l') {
            ++i;
        } else if (c == 'h') {
            ++i;
            if (fmt_at(i) == 'h') ++i;
        } else if (spec->kind == X86_VAR_WSPRINTF_W && (c == 'w' || c == 'I')) {
            ++i;
        } else if (spec->kind != X86_VAR_WSPRINTF_W && c == 'j') {
            is64 = true; ++i;
        } else if (spec->kind != X86_VAR_WSPRINTF_W &&
                   (c == 'z' || c == 't' || c == 'I')) {
            ++i;  // guest size_t/ptrdiff_t are 32-bit slots
        }
        c = fmt_at(i);
        if (!c) break;
        ++i;
        if (width_star) push(read32());
        if (prec_star) push(read32());
        if (c == 's' || c == 'S') {
            uint32_t v = read32();
            push(v ? (uint64_t)(uintptr_t)(ctx->mem.base + v) : 0);
        } else if (c == 'p' || c == 'c' || c == 'C') {
            push(read32());
        } else if (c == 'd' || c == 'i' || c == 'u' || c == 'x' ||
                   c == 'X' || c == 'o') {
            push(is64 ? read64() : read32());
        } else if (spec->kind != X86_VAR_WSPRINTF_W &&
                   (c == 'f' || c == 'F' || c == 'e' || c == 'E' ||
                    c == 'g' || c == 'G')) {
            push(read64());  // x86 double: two guest slots, one host slot
        } else if (spec->kind == X86_VAR_WSPRINTF_W) {
            push(read32());  // ws_wformat_impl consumes a slot per spec
        }
        // CRT formatters print an unknown specifier (%a, %n, %L, ...)
        // literally and consume no argument; mirror that exactly.
    }
    if (nvar > 16 && ctx->log) {
        char buf[160];
        snprintf(buf, sizeof(buf),
                 "x86_bridge: %s!%s variadic args truncated %d -> 16",
                 module, symbol, nvar);
        ctx->log(buf);
    }
    for (int i = 0; i < spec->fixed; i++) {
        uint32_t v = args[i];
        bool ptr = (spec->fixed_ptr_mask & (1u << i)) != 0;
        if (i == spec->file_arg) {
            // Keep the page-mapped heuristic for FILE*: the bridge's
            // os_file_of expects whatever the generic path used to pass.
            ptr = v >= 0x10000u && v < 0x80000000u &&
                  x86_page_mapped(ctx, v >> X86_PAGE_SHIFT);
        }
        plan->host_args[i] =
            (ptr && v) ? (uint64_t)(uintptr_t)(ctx->mem.base + v) : v;
    }
    if (spec->va_arg >= 0) {
        plan->host_args[spec->va_arg] =
            (uint64_t)(uintptr_t)plan->va_slots;
        plan->ncall = spec->fixed;
    } else {
        const int passed = nvar < 16 ? nvar : 16;
        for (int i = 0; i < passed; i++)
            plan->host_args[spec->fixed + i] = plan->va_slots[i];
        plan->ncall = spec->fixed + passed;
    }
    return true;
}

// Call an already-resolved 64-bit bridge function with 32-bit arguments.
static uint32_t x86_call_fn(x86_context* ctx, void* fn, const char* module,
                            const char* symbol, uint32_t* args, int nargs) {
    if (x86_kernel_module(module)) {
        if (sym_eq(symbol,"CreateIoRing")) {
            if (!x86_nt_span(ctx,args[5],4)) return 0x80070057;
            using Create = i32(TRT_BRIDGE_ABI*)(u32,u64,u32,u32,void**);
            void* handle=nullptr;
            const u32 rc=((Create)fn)(args[0],args[1] | ((u64)args[2]<<32),args[3],args[4],&handle);
            x86_mem_write32(ctx,args[5],(u32)(uintptr_t)handle);
            return rc;
        }
        if (sym_eq(symbol,"InterlockedIncrement64") || sym_eq(symbol,"InterlockedDecrement64") ||
            sym_eq(symbol,"InterlockedCompareExchange64") || sym_eq(symbol,"InterlockedExchangeAdd64")) {
            if ((args[0]&7) || !x86_nt_span(ctx,args[0],8)) {
                ctx->last_error=87; ctx->regs.edx=0; return 0;
            }
            auto* v=(volatile i64*)(ctx->mem.base+args[0]);
            i64 result;
            if (nargs==1) result=((i64(TRT_BRIDGE_ABI*)(volatile i64*))fn)(v);
            else {
                const i64 a=(i64)((u64)args[2]<<32 | args[1]);
                if (nargs==3) result=((i64(TRT_BRIDGE_ABI*)(volatile i64*,i64))fn)(v,a);
                else if (nargs==5) {
                    const i64 b=(i64)((u64)args[4]<<32 | args[3]);
                    result=((i64(TRT_BRIDGE_ABI*)(volatile i64*,i64,i64))fn)(v,a,b);
                } else return 0;
            }
            ctx->regs.edx=(u32)((u64)result>>32);
            return (u32)result;
        }
    }
    if (mod_eq(module,"kernel32") && sym_eq(symbol,"GetPrivateProfileSectionNamesW")) {
        if (!args[0] || !args[1] || args[1]>0x7fffffff ||
            !x86_nt_span(ctx,args[0],2*args[1]) || !x86_process_text(ctx,args[2],true,false)) {
            ctx->last_error=87; return 0;
        }
        using Names = u32 (TRT_BRIDGE_ABI*)(void*,u32,const void*);
        return ((Names)fn)(ctx->mem.base+args[0],args[1],args[2] ? ctx->mem.base+args[2] : nullptr);
    }
    if (mod_eq(module,"user32")) {
        auto ptr=[&](u32 va)->void* { return va ? ctx->mem.base+va : nullptr; };
        void* wnd=(void*)(uintptr_t)args[0];
        auto bad=[&]() -> u32 { ctx->last_error=87; return 0; };
        if (sym_eq(symbol,"SetLastErrorEx")) { ctx->last_error=args[0]; return 0; }
        if (sym_eq(symbol,"DialogBoxIndirectParamA")) {
            // Dialog host slice: a NULL DLGPROC runs the real modal
            // loop (DefDlgProc + queued Enter/Escape). A guest x86
            // DLGPROC cannot be called back yet -- named failure,
            // never an invented IDOK.
            if (args[3]) { ctx->last_error=50; return ~0u; }
            if (!args[1] || !x86_nt_span(ctx,args[1],18)) {
                ctx->last_error=87; return ~0u;
            }
            using DlgBox = void* (TRT_BRIDGE_ABI*)(void*,const void*,void*,
                                                   void*,int64_t);
            void* r = ((DlgBox)fn)((void*)(uintptr_t)args[0],ptr(args[1]),
                                   (void*)(uintptr_t)args[2],nullptr,
                                   (int32_t)args[4]);
            if (r==(void*)(intptr_t)-1) ctx->last_error=trt_GetLastError();
            return (u32)(uintptr_t)r;
        }
        if (sym_eq(symbol,"TranslateMDISysAccel")) {
            if (!x86_nt_span(ctx,args[1],28)) return bad();
            u32 msg[6] = {args[0],0,x86_mem_read32(ctx,args[1]+4),0,x86_mem_read32(ctx,args[1]+8),0};
            return ((int(TRT_BRIDGE_ABI*)(void*,void*))fn)(wnd,msg);
        }
        if (sym_eq(symbol,"GetWindowInfo")) {
            if (!x86_nt_span(ctx,args[1],60)) return bad();
            return ((int(TRT_BRIDGE_ABI*)(void*,void*))fn)(wnd,ptr(args[1]));
        }
        if (sym_eq(symbol,"GetScrollInfo") || sym_eq(symbol,"SetScrollInfo")) {
            if (!x86_nt_span(ctx,args[2],4)) return bad();
            u32 size=x86_mem_read32(ctx,args[2]);
            if ((size!=24 && size!=28) || !x86_nt_span(ctx,args[2],size)) return bad();
            if (nargs==3) return ((int(TRT_BRIDGE_ABI*)(void*,int,void*))fn)(wnd,args[1],ptr(args[2]));
            return ((int(TRT_BRIDGE_ABI*)(void*,int,void*,int))fn)(wnd,args[1],ptr(args[2]),args[3]);
        }
        if (sym_eq(symbol,"OemToCharA")) {
            if (!args[0] || !x86_process_text(ctx,args[0],false,false) ||
                !x86_nt_span(ctx,args[1],(u32)strlen((char*)ptr(args[0]))+1)) return bad();
            return ((int(TRT_BRIDGE_ABI*)(void*,void*))fn)(ptr(args[0]),ptr(args[1]));
        }
        const bool append=sym_eq(symbol,"AppendMenuW") || sym_eq(symbol,"AppendMenuA");
        if (append || sym_eq(symbol,"InsertMenuW") ||
            sym_eq(symbol,"ModifyMenuA") || sym_eq(symbol,"ModifyMenuW")) {
            const int index=append ? 3 : 4;
            const bool w=symbol[strlen(symbol)-1]=='W';
            if (args[index-2] & (4|0x100)) { ctx->last_error=50; return 0; }
            void* text=nullptr;
            if (!(args[index-2]&0x800)) {
                if (!x86_process_text(ctx,args[index],w,false)) return bad();
                text=ptr(args[index]);
            }
            if (append) return ((int(TRT_BRIDGE_ABI*)(void*,u32,u64,void*))fn)(wnd,args[1],args[2],text);
            return ((int(TRT_BRIDGE_ABI*)(void*,u32,u32,u64,void*))fn)(wnd,args[1],args[2],args[3],text);
        }
        if (sym_eq(symbol,"GetMenuStringW")) {
            if (args[2] && args[3] && (args[3]>0x7fffffff || !x86_nt_span(ctx,args[2],args[3]*2))) return bad();
            return ((int(TRT_BRIDGE_ABI*)(void*,u32,void*,int,u32))fn)(wnd,args[1],ptr(args[2]),args[3],args[4]);
        }
        if (sym_eq(symbol,"GetTabbedTextExtentW")) {
            if (args[2]>32767 || args[3]>4096 || !x86_nt_span(ctx,args[1],2*(args[2] ? args[2] : 1)) ||
                (args[3] && !x86_nt_span(ctx,args[4],args[3]*4))) return bad();
            return ((u32(TRT_BRIDGE_ABI*)(void*,void*,int,int,void*))fn)(wnd,ptr(args[1]),args[2],args[3],ptr(args[4]));
        }
        if (sym_eq(symbol,"ScrollWindow")) {
            if ((args[3] && !x86_nt_span(ctx,args[3],16)) || (args[4] && !x86_nt_span(ctx,args[4],16))) return bad();
            return ((int(TRT_BRIDGE_ABI*)(void*,int,int,void*,void*))fn)(wnd,args[1],args[2],ptr(args[3]),ptr(args[4]));
        }
        if (sym_eq(symbol,"LoadMenuIndirectW")) {
            if (!x86_nt_span(ctx,args[0],4)) return bad();
            u32 skip=x86_mem_read16(ctx,args[0]+2);
            if (!x86_nt_span(ctx,args[0],4+skip+65536)) return bad();
            return (u32)(uintptr_t)((void*(TRT_BRIDGE_ABI*)(void*))fn)(ptr(args[0]));
        }
    }
    if (mod_eq(module,"kernel32") &&
        (sym_eq(symbol,"RemoveDirectoryA") || sym_eq(symbol,"RemoveDirectoryW"))) {
        if (!args[0] || !x86_process_text(ctx,args[0],sym_eq(symbol,"RemoveDirectoryW"),false)) {
            ctx->last_error = 87; return 0;
        }
        using Remove = int (TRT_BRIDGE_ABI*)(const void*);
        int ok = reinterpret_cast<Remove>(fn)(ctx->mem.base + args[0]);
        if (!ok) ctx->last_error = (int)trt_GetLastError();
        return ok;
    }
    if (mod_eq(module,"user32") &&
        (sym_eq(symbol,"DrawTextExA") || sym_eq(symbol,"DrawTextExW") ||
         sym_eq(symbol,"DrawEdge") || sym_eq(symbol,"DrawFocusRect"))) {
        void* dc = (void*)(uintptr_t)args[0];
        if (nargs == 6) {
            const bool w = sym_eq(symbol,"DrawTextExW");
            const i32 n = (i32)args[2];
            if (!args[1] || n < -1 || n > 32767 ||
                (n < 0 && !x86_process_text(ctx,args[1],w,false)) ||
                (n >= 0 && !x86_nt_span(ctx,args[1],(n ? n : 1)*(w ? 2 : 1))) ||
                !x86_nt_span(ctx,args[3],16) || (args[5] && !x86_nt_span(ctx,args[5],20))) {
                ctx->last_error = 87; return 0;
            }
            using Draw = int (TRT_BRIDGE_ABI*)(void*,void*,int,void*,u32,void*);
            return reinterpret_cast<Draw>(fn)(dc,ctx->mem.base+args[1],n,ctx->mem.base+args[3],
                                               args[4],args[5] ? ctx->mem.base+args[5] : nullptr);
        }
        if (!x86_nt_span(ctx,args[1],16)) { ctx->last_error=87; return 0; }
        using Edge = int (TRT_BRIDGE_ABI*)(void*,void*,u32,u32);
        using Focus = int (TRT_BRIDGE_ABI*)(void*,void*);
        if (nargs == 4) return reinterpret_cast<Edge>(fn)(dc,ctx->mem.base+args[1],args[2],args[3]);
        if (nargs == 2) return reinterpret_cast<Focus>(fn)(dc,ctx->mem.base+args[1]);
        ctx->last_error = 87;
        return 0;
    }
    // A host function table is neither addressable nor callable by a PE32 guest.
    if ((mod_eq(module, "secur32") || mod_eq(module, "sspicli")) &&
        (sym_eq(symbol,"InitSecurityInterfaceA") || sym_eq(symbol,"InitSecurityInterfaceW"))) {
        ctx->last_error = 50;
        return 0;
    }
    if (mod_eq(module, "advapi32")) {
        const bool get = sym_eq(symbol,"RegGetValueA") || sym_eq(symbol,"RegGetValueW");
        const bool enumerate = sym_eq(symbol,"RegEnumValueA") || sym_eq(symbol,"RegEnumValueW");
        if (get || enumerate) {
            const bool w = sym_eq(symbol,"RegGetValueW") || sym_eq(symbol,"RegEnumValueW");
            const int first = get ? 4 : 5;
            const u32 type = args[first], data = args[first+1], size = args[first+2];
            auto ptr = [&](u32 a) -> void* { return a ? ctx->mem.base+a : nullptr; };
            if ((type && !x86_nt_span(ctx,type,4)) || (size && !x86_nt_span(ctx,size,4)) ||
                (data && !size)) return 87;
            u32 cap = data ? x86_mem_read32(ctx,size) : 0;
            if (data && !x86_nt_span(ctx,data,cap ? cap : 1)) return 87;
            int rc;
            if (get) {
                if (!x86_process_text(ctx,args[1],w,false) ||
                    !x86_process_text(ctx,args[2],w,false)) return 87;
                using Get = int (TRT_BRIDGE_ABI*)(u64,const void*,const void*,u32,void*,void*,u32*);
                rc = reinterpret_cast<Get>(fn)(args[0],ptr(args[1]),ptr(args[2]),args[3],
                                               ptr(type),ptr(data),size ? &cap : nullptr);
            } else {
                if (args[4] || !args[2] || !x86_nt_span(ctx,args[3],4)) return 87;
                u32 len = x86_mem_read32(ctx,args[3]);
                const u32 limit = len > 128 ? 128 : len;
                if (limit && !x86_nt_span(ctx,args[2],limit*(w ? 2 : 1))) return 87;
                using Enum = int (TRT_BRIDGE_ABI*)(u64,u32,void*,u32*,void*,void*,void*,u32*);
                rc = reinterpret_cast<Enum>(fn)(args[0],args[1],ptr(args[2]),&len,nullptr,
                                                ptr(type),ptr(data),size ? &cap : nullptr);
                if (!rc) x86_mem_write32(ctx,args[3],len);
            }
            if (size && (!rc || rc == 234)) x86_mem_write32(ctx,size,cap);
            return rc;
        }
        if (sym_eq(symbol,"RegCreateKeyExW") || sym_eq(symbol,"RegOpenKeyExW") || sym_eq(symbol,"RegEnumKeyExW"))
            return reg_key32<u16>(ctx,fn,symbol,args);
        if (sym_eq(symbol,"RegCreateKeyExA") || sym_eq(symbol,"RegOpenKeyExA") || sym_eq(symbol,"RegEnumKeyExA"))
            return reg_key32<char>(ctx,fn,symbol,args);
    }
    if (mod_eq(module, "opengl32")) {
        if (sym_eq(symbol,"glSelectBuffer") || sym_eq(symbol,"glFeedbackBuffer")) {
            const bool fb=sym_eq(symbol,"glFeedbackBuffer");
            const u32 count=args[0], va=args[fb ? 2 : 1];
            void* dest=(count<=0x3fffffff && !(va&3) && x86_nt_span(ctx,va,count*4))
                      ? ctx->mem.base+va : nullptr;
            if (fb) ((void(TRT_BRIDGE_ABI*)(i32,u32,float*))fn)(i32(count),args[1],(float*)dest);
            else ((void(TRT_BRIDGE_ABI*)(i32,u32*))fn)(i32(count),(u32*)dest);
            return 0;
        }
        if (sym_eq(symbol,"glPolygonStipple") || sym_eq(symbol,"glGetPolygonStipple")) {
            if (x86_nt_span(ctx,args[0],128))
                ((void(TRT_BRIDGE_ABI*)(void*))fn)(ctx->mem.base+args[0]);
            return 0;
        }
        if (sym_eq(symbol,"glClipPlane") || sym_eq(symbol,"glGetClipPlane")) {
            if (x86_nt_span(ctx,args[1],32)) {
                double values[4];
                memcpy(values,ctx->mem.base+args[1],32);
                ((void(TRT_BRIDGE_ABI*)(u32,double*))fn)(args[0],values);
                if (sym_eq(symbol,"glGetClipPlane")) memcpy(ctx->mem.base+args[1],values,32);
            }
            return 0;
        }
        if (sym_eq(symbol,"glTexGendv")) {
            u32 n=args[1]==0x2500 ? 8 : 32;
            if (x86_nt_span(ctx,args[2],n)) {
                double values[4]{};
                memcpy(values,ctx->mem.base+args[2],n);
                ((void(TRT_BRIDGE_ABI*)(u32,u32,const double*))fn)(args[0],args[1],values);
            }
            return 0;
        }
        if (sym_eq(symbol,"glTexGend")) {
            double value;
            memcpy(&value,args+2,8);
            ((void(TRT_BRIDGE_ABI*)(u32,u32,double))fn)(args[0],args[1],value);
            return 0;
        }
        if (sym_eq(symbol,"glTexGenf")) {
            float value;
            memcpy(&value,args+2,4);
            ((void(TRT_BRIDGE_ABI*)(u32,u32,float))fn)(args[0],args[1],value);
            return 0;
        }
        if (sym_eq(symbol,"glAreTexturesResident")) {
            using Query = u32(TRT_BRIDGE_ABI*)(u32,const u32*,u8*);
            if (!args[0] || args[0]>0x3fffffffu ||
                !x86_nt_span(ctx,args[1],args[0]*4) || !x86_nt_span(ctx,args[2],args[0]))
                return ((Query)fn)(args[0],nullptr,nullptr);
            return ((Query)fn)(args[0],(const u32*)(ctx->mem.base+args[1]),ctx->mem.base+args[2]);
        }
        if (sym_eq(symbol,"glFogiv") || sym_eq(symbol,"glLightModeliv")) {
            const u32 len=(args[0]==0xb66 || args[0]==0xb53) ? 16 : 4;
            if (x86_nt_span(ctx,args[1],len))
                ((void(TRT_BRIDGE_ABI*)(u32,const void*))fn)(args[0],ctx->mem.base+args[1]);
            return 0;
        }
        if (sym_eq(symbol,"glLightiv") || sym_eq(symbol,"glMaterialiv") ||
            sym_eq(symbol,"glTexGeniv") || sym_eq(symbol,"glTexEnviv")) {
            const u32 len=(sym_eq(symbol,"glLightiv") || sym_eq(symbol,"glMaterialiv")) ? 16 : 4;
            if (x86_nt_span(ctx,args[2],len))
                ((void(TRT_BRIDGE_ABI*)(u32,u32,const void*))fn)(args[0],args[1],ctx->mem.base+args[2]);
            return 0;
        }
        // Immediate commands take unpromoted IEEE floats, never host GPRs.
        if (sym_eq(symbol,"glClearAccum") || sym_eq(symbol,"glClearIndex") ||
            sym_eq(symbol,"glPassThrough") || sym_eq(symbol, "glTexCoord1f") || sym_eq(symbol, "glTexCoord2f") ||
            sym_eq(symbol, "glTexCoord3f") || sym_eq(symbol, "glTexCoord4f") ||
            sym_eq(symbol, "glVertex2f") || sym_eq(symbol, "glVertex3f") ||
            sym_eq(symbol, "glVertex4f") || sym_eq(symbol, "glRasterPos2f") ||
            sym_eq(symbol, "glRasterPos3f") || sym_eq(symbol, "glRasterPos4f")) {
            float f[4]{};
            if (nargs < 1 || nargs > 4) return 0;
            memcpy(f, args, nargs * sizeof(float));
            switch (nargs) {
                case 1: reinterpret_cast<void (TRT_BRIDGE_ABI *)(float)>(fn)(f[0]); break;
                case 2: reinterpret_cast<void (TRT_BRIDGE_ABI *)(float,float)>(fn)(f[0],f[1]); break;
                case 3: reinterpret_cast<void (TRT_BRIDGE_ABI *)(float,float,float)>(fn)(f[0],f[1],f[2]); break;
                case 4: reinterpret_cast<void (TRT_BRIDGE_ABI *)(float,float,float,float)>(fn)(f[0],f[1],f[2],f[3]); break;
            }
            return 0;
        }
        if (sym_eq(symbol, "glGetString")) {
            using Query = const u8* (TRT_BRIDGE_ABI*)(u32);
            const auto* text = reinterpret_cast<Query>(fn)(args[0]);
            return x86_static_gl_string(ctx, reinterpret_cast<const char*>(text));
        }
        if (sym_eq(symbol, "glGetStringi")) {
            using Query = const u8* (TRT_BRIDGE_ABI*)(u32, u32);
            const auto* text = reinterpret_cast<Query>(fn)(args[0], args[1]);
            return x86_static_gl_string(ctx, reinterpret_cast<const char*>(text));
        }
        if (sym_eq(symbol, "wglGetExtensionsStringARB")) {
            using Query = const char* (TRT_BRIDGE_ABI*)(void*);
            return x86_static_gl_string(ctx, reinterpret_cast<Query>(fn)(
                reinterpret_cast<void*>(uintptr_t(args[0]))));
        }
        if (sym_eq(symbol, "wglGetExtensionsStringEXT")) {
            using Query = const char* (TRT_BRIDGE_ABI*)();
            return x86_static_gl_string(ctx, reinterpret_cast<Query>(fn)());
        }
    }
    // oleaut32 DATE APIs take a double by value: the generic wide path
    // would pass its bits in a GPR while the bridge reads xmm.
    if (mod_eq(module, "oleaut32") &&
        (sym_eq(symbol, "VarBstrFromDate") || sym_eq(symbol, "#114")) &&
        nargs >= 5) {
        double v;
        const uint32_t words[2] = {args[0], args[1]};
        memcpy(&v, words, sizeof(v));
        void** out = (args[4] && ctx->mem.base)
                         ? reinterpret_cast<void**>(ctx->mem.base + args[4])
                         : nullptr;
        using fn_type = int (TRT_BRIDGE_ABI *)(double, uint32_t, uint32_t,
                                               void**);
        return (uint32_t)reinterpret_cast<fn_type>(fn)(v, args[2], args[3],
                                                       out);
    }
    // R13 oleaut32 Var<X>From{R8,Date} (double, out*) and
    // VarBstrFrom{R8,Date} (double, lcid, flags, out*): same xmm0
    // problem as VarBstrFromDate above, for the whole family.
    if (mod_eq(module, "oleaut32") && symbol &&
        strncmp(symbol, "Var", 3) == 0) {
        const char* from = strstr(symbol, "From");
        const bool dbl_src = from && (!strcmp(from + 4, "R8") ||
                                      !strcmp(from + 4, "Date"));
        const bool flt_src = from && !strcmp(from + 4, "R4");
        const bool bstr_dst = strncmp(symbol, "VarBstrFrom", 11) == 0;
        if (dbl_src && nargs >= (bstr_dst ? 5 : 3)) {
            double v;
            const uint32_t words[2] = {args[0], args[1]};
            memcpy(&v, words, sizeof(v));
            if (bstr_dst) {
                void** out = (args[4] && ctx->mem.base)
                                 ? reinterpret_cast<void**>(ctx->mem.base + args[4])
                                 : nullptr;
                using fn_type = int (TRT_BRIDGE_ABI *)(double, uint32_t,
                                                       uint32_t, void**);
                return (uint32_t)reinterpret_cast<fn_type>(fn)(v, args[2],
                                                               args[3], out);
            }
            void* out = (args[2] && ctx->mem.base)
                            ? reinterpret_cast<void*>(ctx->mem.base + args[2])
                            : nullptr;
            using fn_type = int (TRT_BRIDGE_ABI *)(double, void*);
            return (uint32_t)reinterpret_cast<fn_type>(fn)(v, out);
        }
        if (flt_src && nargs >= (bstr_dst ? 4 : 2)) {
            float v;
            memcpy(&v, &args[0], sizeof(v));
            if (bstr_dst) {
                void** out = (args[3] && ctx->mem.base)
                                 ? reinterpret_cast<void**>(ctx->mem.base + args[3])
                                 : nullptr;
                using fn_type = int (TRT_BRIDGE_ABI *)(float, uint32_t,
                                                       uint32_t, void**);
                return (uint32_t)reinterpret_cast<fn_type>(fn)(v, args[1],
                                                               args[2], out);
            }
            void* out = (args[1] && ctx->mem.base)
                            ? reinterpret_cast<void*>(ctx->mem.base + args[1])
                            : nullptr;
            using fn_type = int (TRT_BRIDGE_ABI *)(float, void*);
            return (uint32_t)reinterpret_cast<fn_type>(fn)(v, out);
        }
    }
    if (mod_eq(module, "oleaut32") &&
        (sym_eq(symbol, "VariantTimeToSystemTime") ||
         sym_eq(symbol, "#185")) &&
        nargs >= 3) {
        double v;
        const uint32_t words[2] = {args[0], args[1]};
        memcpy(&v, words, sizeof(v));
        void* st = (args[2] && ctx->mem.base)
                       ? reinterpret_cast<void*>(ctx->mem.base + args[2])
                       : nullptr;
        using fn_type = int (TRT_BRIDGE_ABI *)(double, void*);
        return (uint32_t)reinterpret_cast<fn_type>(fn)(v, st);
    }
    if (nargs == 3 && mod_eq(module, "opengl32") &&
        sym_eq(symbol, "glGetTexParameteriv")) {
        if (ctx->mem.base && x86_nt_span(ctx, args[2], sizeof(int))) {
            using fn_type = void (TRT_BRIDGE_ABI *)(uint32_t, uint32_t, int*);
            reinterpret_cast<fn_type>(fn)(args[0], args[1],
                reinterpret_cast<int*>(ctx->mem.base + args[2]));
        }
        return 0;
    }
    if (nargs == 3 && mod_eq(module, "opengl32") &&
        sym_eq(symbol, "glTexGenfv")) {
        if (ctx->mem.base && x86_nt_span(ctx, args[2], sizeof(float))) {
            using fn_type = void (TRT_BRIDGE_ABI *)(uint32_t, uint32_t, const float*);
            reinterpret_cast<fn_type>(fn)(args[0], args[1],
                reinterpret_cast<const float*>(ctx->mem.base + args[2]));
        }
        return 0;
    }
    if (nargs == 3 && mod_eq(module, "opengl32") &&
        sym_eq(symbol, "glTexEnvfv")) {
        if (ctx->mem.base && x86_nt_span(ctx, args[2], sizeof(float))) {
            using fn_type = void (TRT_BRIDGE_ABI *)(uint32_t, uint32_t, const float*);
            reinterpret_cast<fn_type>(fn)(args[0], args[1],
                reinterpret_cast<const float*>(ctx->mem.base + args[2]));
        }
        return 0;
    }

    // NOTE: this only rejects a name running past 32K chars without NUL (or
    // past the 4 GB edge). It does NOT detect a bogus in-arena pointer:
    // xg_ensure_reserved commits the whole 4 GB arena up front, so any
    // in-arena VA reads as (empty) memory. The host-fault fix is the
    // ptr_mask translation below, not this check.
    if (const auto* sync = lookup_sync_name_spec(module, symbol)) {
        if (sync->name_arg < nargs && args[sync->name_arg] &&
            (!ctx->mem.base ||
             !x86_process_text(ctx, args[sync->name_arg], sync->wide, false))) {
            ctx->last_error = 87;  // ERROR_INVALID_PARAMETER
            return 0;
        }
    }

    // Widen every argument to 64 bits. On both Win64 and SysV x64 an integer
    // argument narrower than 64 bits occupies the low bits of its register
    // slot, so a bridge expecting a 32-bit int reads the correct value, while
    // a bridge expecting a pointer gets the full host address.
    uint32_t mask = lookup_ptr_mask(ctx, module, symbol, args, nargs);
    static int trace = -1;
    if (trace < 0) { const char* e = getenv("TRT_X86_TRACE"); trace = (e && e[0] == '1') ? 1 : 0; }
    if (trace && ctx->log) {
        char t[256];
        snprintf(t, sizeof(t), "x86: call %s!%s nargs=%d a0=%08x a1=%08x mask=%x",
                 module, symbol, nargs, args[0], nargs > 1 ? args[1] : 0u, mask);
        ctx->log(t);
    }
    uint64_t a[24] = {0};
    // A 64-bit parameter arrives as two guest stack slots (low dword then high
    // dword) and has to be re-joined into one host argument; everything after
    // it shifts down by a slot.  Only entries the table marks wide take this
    // path, so an ordinary call still widens slot-for-slot.
    const unsigned wide = lookup_wide_mask(module, symbol);
    if (wide && mod_eq(module, "opengl32") && gl_double_command(symbol)) {
        call_gl_doubles(fn, args, nargs);
        return 0;
    }
    x86_variadic_plan var_plan;
    const bool variadic =
        !wide && x86_plan_variadic(ctx, module, symbol, args, &var_plan);
    int ncall = nargs;
    if (variadic) {
        ncall = var_plan.ncall;
        for (int i = 0; i < ncall; i++) a[i] = var_plan.host_args[i];
    } else if (wide) {
        int slot = 0, p = 0;
        while (slot < nargs && p < 16) {
            if (wide & (1u << p)) {
                uint32_t lo = args[slot];
                uint32_t hi = (slot + 1 < nargs) ? args[slot + 1] : 0;
                a[p++] = (uint64_t)lo | ((uint64_t)hi << 32);
                slot += 2;
            } else {
                uint32_t v = args[slot];
                if ((mask & (1u << slot)) && ctx->mem.base && v) {
                    // Guest VA -> host pointer into the contiguous 4GB reservation.
                    a[p] = (uint64_t)(uintptr_t)(ctx->mem.base + v);
                } else {
                    a[p] = (uint64_t)v;
                }
                ++p;
                ++slot;
            }
        }
        ncall = p;
    } else {
        for (int i = 0; i < 16; i++) {
            uint32_t v = (i < nargs) ? args[i] : 0;
            if (i < nargs && (mask & (1u << i)) && ctx->mem.base && v) {
                // Guest VA -> host pointer into the contiguous 4GB reservation.
                a[i] = (uint64_t)(uintptr_t)(ctx->mem.base + v);
            } else {
                a[i] = (uint64_t)v;
            }
        }
    }

    if (ncall < 0 || ncall > 24) {
        char buf[256];
        snprintf(buf, sizeof(buf), "x86_bridge: too many args (%d) for %s!%s", ncall, module, symbol);
        if (ctx->log) ctx->log(buf);
        return 0;
    }
    x86_generic_bridge_fn gfn = (x86_generic_bridge_fn)fn;
    uint64_t r = 0;
#if defined(_WIN32)
    uint32_t seh_code = 0, seh_op = 0;
    uint64_t seh_addr = 0;
    if (!x86_invoke_bridge_seh(gfn, ncall, a, &r, &seh_code, &seh_op, &seh_addr)) {
        uint32_t guest_va = 0;
        const uintptr_t base = (uintptr_t)ctx->mem.base;
        if (base && seh_addr >= base && seh_addr < base + (1ull << 32)) {
            guest_va = (uint32_t)(seh_addr - base);
        } else if (seh_addr < (1ull << 32)) {
            guest_va = (uint32_t)seh_addr;
        }
        if (ctx->log) {
            char buf[256];
            snprintf(buf, sizeof(buf),
                     "x86_bridge: contained SEH 0x%08x in %s!%s (op=%u guest_va=0x%08x eip=0x%08x)",
                     seh_code, module ? module : "?", symbol ? symbol : "?",
                     seh_op, guest_va, ctx->regs.eip);
            ctx->log(buf);
        }
        if (seh_code == 0xC0000005u || seh_code == 0xC0000006u) {
            const uint32_t params[2] = {seh_op, guest_va};
            x86_raise_guest_or_halt(ctx, seh_code, 0, 2, params, symbol ? symbol : "bridge");
        } else {
            x86_raise_guest_or_halt(ctx, seh_code, 0, 0, nullptr, symbol ? symbol : "bridge");
        }
        return 0;
    }
#else
    switch (ncall) {
        case 0: r = gfn(); break;
        case 1: r = gfn(a[0]); break;
        case 2: r = gfn(a[0], a[1]); break;
        case 3: r = gfn(a[0], a[1], a[2]); break;
        case 4: r = gfn(a[0], a[1], a[2], a[3]); break;
        case 5: r = gfn(a[0], a[1], a[2], a[3], a[4]); break;
        case 6: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5]); break;
        case 7: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6]); break;
        case 8: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]); break;
        case 9: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8]); break;
        case 10: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9]); break;
        case 11: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10]); break;
        case 12: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11]); break;
        case 13: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12]); break;
        case 14: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13]); break;
        case 15: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14]); break;
        case 16: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15]); break;
        case 17: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15], a[16]); break;
        case 18: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15], a[16], a[17]); break;
        case 19: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15], a[16], a[17], a[18]); break;
        case 20: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15], a[16], a[17], a[18], a[19]); break;
        case 21: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15], a[16], a[17], a[18], a[19], a[20]); break;
        case 22: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15], a[16], a[17], a[18], a[19], a[20], a[21]); break;
        case 23: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15], a[16], a[17], a[18], a[19], a[20], a[21], a[22]); break;
        case 24: r = gfn(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15], a[16], a[17], a[18], a[19], a[20], a[21], a[22], a[23]); break;
        default: break;
    }
#endif

    if (mod_eq(module, "msvcrt")) {
        // Win32 returns a 64-bit offset in EDX:EAX and a pointer in EAX.
        if (sym_eq(symbol, "_telli64")) ctx->regs.edx = (uint32_t)(r >> 32);
        if (sym_eq(symbol, "_ultoa")) return r ? args[1] : 0;
    }
    return (uint32_t)r;
}

static int special_import(x86_context* ctx, const char* module, const char* symbol,
                          const uint32_t* args, uint32_t* out);
static bool x86_guest_string_copy(x86_context* ctx, const char* module, const char* symbol,
                                 const uint32_t* args, uint32_t* out);
static int x86_create_process(x86_context* ctx, const char* module, const char* symbol,
                              const u32* args, u32* out);
static bool x86_gl_get_proc(x86_context* ctx, const char* module, const char* symbol,
                            u32 name_va, u32* out);

static bool x86_msvcp_clock(const char* module, const char* symbol) {
    return module && symbol && (mod_eq(module, "msvcp140") || mod_eq(module, "msvcp140_app")) &&
           (sym_eq(symbol, "_Query_perf_counter") || sym_eq(symbol, "_Query_perf_frequency"));
}

static u32 x86_msvcp_clock_result(x86_context* ctx, const char* symbol) {
    const u64 value = sym_eq(symbol, "_Query_perf_frequency") ?
        trt_msvcp_query_perf_frequency() : trt_msvcp_query_perf_counter();
    ctx->regs.edx = u32(value >> 32);
    return u32(value);
}

static bool x86_vc10_guest_export(const char* symbol) {
    if (!symbol) return false;
    if (trt_pe32_find_ci(symbol)) return true;
    // Restrict dynamic probes and legacy calls to exports with a PE32
    // implementation. Returning a native CRT address can corrupt guest FILE
    // and heap layouts even when the symbol's name matches.
    constexpr const char* supported[] = {
        "malloc", "_malloc_crt", "calloc", "realloc", "free", "_initterm", "_initterm_e",
        "_vsnprintf_s", "strcpy_s", "strncpy_s", "_errno",
        "fopen", "fopen_s", "fclose", "fread", "fwrite", "clearerr", "feof", "ferror",
        "ftell", "fseek", "fflush", "fgetc", "fgets", "fputc", "fputs", "__iob_func",
        "_byteswap_ushort", "_byteswap_ulong", "_byteswap_uint64",
        "_rotl", "_rotr", "_lrotl", "_lrotr", "_rotl64", "_rotr64", "floor",
    };
    for (const char* name : supported)
        if (sym_eq(symbol, name)) return true;
    return false;
}

// Resolve then call (public entry used by the older direct-call path).
uint32_t x86_call_bridge(x86_context* ctx, const char* module, const char* symbol,
                         uint32_t* args, int nargs) {
    uint32_t result = 0;
    if (nargs == 1 && x86_gl_get_proc(ctx, module, symbol, args[0], &result)) return result;
    if (x86_msvcp_clock(module, symbol)) return x86_msvcp_clock_result(ctx, symbol);
    if (nargs >= 1 && nargs <= 16 && args) {
        uint32_t local_str[16]{};
        memcpy(local_str, args, (size_t)nargs * sizeof(uint32_t));
        if (x86_guest_string_copy(ctx, module, symbol, local_str, &result))
            return result;
    }
    if (nargs == 10 && x86_create_process(ctx, module, symbol, args, &result))
        return result;
    if (int words=trt_legacy_slots(module,symbol); words>=0) {
        uint32_t local[16]{};
        if (nargs>=words && nargs<=16 && (args || !nargs)) {
            if (nargs) memcpy(local,args,nargs*sizeof(*args));
            if (special_import(ctx,module,symbol,local,&result)) return result;
        }
        ctx->running = 0;
        ctx->execution = X86_EXEC_UNHANDLED_TRAP;
        return 0;
    }
    if (mod_eq(module, "msvcr100")) {
        if ((x86_vc10_guest_export(symbol) || trt_pe32_find_vc10_exception(symbol)) &&
            special_import(ctx, module, symbol, args, &result))
            return result;
        if (ctx->log) ctx->log("x86_bridge: unsupported PE32 VC10 direct call");
        return 0;
    }
    if (mod_eq(module, "msvcr120") && x86_vc10_guest_export(symbol) &&
        special_import(ctx, module, symbol, args, &result))
        return result;
    if (mod_eq(module, "msvcrt") &&
        (sym_eq(symbol, "_vsnprintf_s") || sym_eq(symbol, "strcpy_s") || sym_eq(symbol, "strncpy_s")) &&
        special_import(ctx, module, symbol, args, &result))
        return result;
    void* fn = trt_resolve_symbol(module, symbol);
    if (!fn) {
        char buf[256];
        snprintf(buf, sizeof(buf), "x86_bridge: unresolved %s!%s -> returning 0", module, symbol);
        if (ctx->log) ctx->log(buf);
        return 0;
    }
    return x86_call_fn(ctx, fn, module, symbol, args, nargs);
}


// ---- Generated ABI table -------------------------------------------------
// tools/gen_abi_entries.py reads Wine's DLL specs (calling convention + exact
// parameter list for every export) and Tiramisu's own bridge prototypes for
// the extensions those specs do not list, then writes gen/gen_abi_arity.inc.
// The hand table below predates it and still wins where it has an entry.
// `cdecl` is a calling-convention keyword under MSVC, so the flag is is_cdecl.
// `wide` is a bitmask over parameters: bit i set means parameter i arrives as
// two guest stack slots (an int64/double, or an 8-byte struct by value) and
// gets merged before the bridge sees it.
struct gen_abi_ent {
    const char* mod;
    const char* sym;
    int n;
    unsigned is_cdecl;
    unsigned wide;
};
static const gen_abi_ent k_gen_abi[] = {
#define ABI_ENTRY(m, s, n) { m, s, n, 0, 0 },
#define ABI_CDECL(m, s, n) { m, s, n, 1, 0 },
#define ABI_WIDE(m, s, n, w) { m, s, n, 0, w },
#include "gen/gen_abi_arity.inc"
#undef ABI_ENTRY
#undef ABI_CDECL
#undef ABI_WIDE
};

// Lane 10: an api-ms-*/ext-ms-* contract is forwarded by the loader to the DLL
// that implements it (apiset.cpp), and that DLL's exports carry the ABI. The
// arity tables are keyed on the implementing DLL, so answer a contract name
// with its target's entry (api-ms-win-core-com-* -> combase, ...-sidebyside
// -> kernel32, ...-shcore-scaling-* -> shcore). Returns mod unchanged when the
// name is not a contract or the contract is unknown.
static const char* abi_apiset_target(const char* mod, char* buf, size_t bufsz) {
    if (!mod || !trt_apiset_is_contract(mod)) return mod;
    const char* t = trt_apiset_target(mod);
    if (!t) return mod;
    size_t n = strcspn(t, ".");
    if (n == 0 || n >= bufsz) return mod;
    for (size_t i = 0; i < n; ++i) {
        char c = t[i];
        buf[i] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    }
    buf[n] = 0;
    return buf;
}

// Forwarder modules: the sibling DLL exports the same symbols with the same
// conventions, so the generated table (and therefore one ABI answer) covers
// both. Mirrors the hand table's alias list further down.
static const char* abi_module_alias(const char* mod) {
    static const struct { const char* from; const char* to; } k_alias[] = {
        {"kernelbase", "kernel32"}, {"winmmbase", "winmm"},
        {"wsock32", "ws2_32"}, {"dstoragecore", "dstorage"},
        {"sechost", "advapi32"}, {"d3d12core", "d3d12"},
        {"shfolder", "shell32"}, {"dbgcore", "dbghelp"},
        {"imagehlp", "dbghelp"}, {"xaudio2_9redist", "xaudio2_9"},
        {"sspicli", "secur32"},
        // D3DX8 shares the identical-signature subset of D3DX9 (Wine has no
        // d3dx8 spec); differing entry points are overridden below.
        {"d3dx8_92", "d3dx9_36"}, {"d3dx8_81", "d3dx9_36"},
    };
    for (const auto& a : k_alias)
        if (strcasecmp(a.from, mod) == 0) return a.to;
    if (strncasecmp(mod, "api-ms-win-core-registry", 25) == 0) return "advapi32";
    if (strncasecmp(mod, "api-ms-win-core-version", 24) == 0) return "version";
    return mod;
}

// Case-insensitive on the module, exact on the symbol, with the generated
// file sorted by the same key. Returns the argument count, or -1 when the
// symbol is not in the generated table; *cdecl_out reports the convention.
static int lookup_generated_abi(const char* module, const char* symbol,
                                int* cdecl_out, unsigned* wide_out = nullptr) {
    if (!module || !symbol) return -1;
    char mod[64];
    size_t n = strcspn(module, ".");
    if (n == 0 || n >= sizeof(mod)) return -1;
    memcpy(mod, module, n);
    mod[n] = 0;
    for (size_t i = 0; i <= n; ++i)
        if (mod[i] >= 'A' && mod[i] <= 'Z') mod[i] = (char)(mod[i] - 'A' + 'a');
    char orig_mod[64];
    memcpy(orig_mod, mod, sizeof(orig_mod));
    const char* canon = abi_module_alias(mod);
    if (canon != mod) {
        n = strlen(canon);
        if (n >= sizeof(mod)) return -1;
        memcpy(mod, canon, n + 1);
    }
    char apibuf[64];
    const char* apit = abi_apiset_target(mod, apibuf, sizeof(apibuf));
    if (apit != mod) {
        n = strlen(apit);
        memcpy(mod, apit, n + 1);
    }
    auto search = [&](const char* m) -> int {
        int lo = 0, hi = (int)(sizeof(k_gen_abi) / sizeof(k_gen_abi[0])) - 1;
        while (lo <= hi) {
            int mid = lo + (hi - lo) / 2;
            int c = strcasecmp(k_gen_abi[mid].mod, m);
            if (c == 0) c = strcmp(k_gen_abi[mid].sym, symbol);
            if (c == 0) {
                if (cdecl_out) *cdecl_out = (int)k_gen_abi[mid].is_cdecl;
                if (wide_out) *wide_out = k_gen_abi[mid].wide;
                return k_gen_abi[mid].n;
            }
            if (c < 0) lo = mid + 1; else hi = mid - 1;
        }
        return -1;
    };
    int hit = search(mod);
    // Aliased modules may also carry their own pinned entries (d3dx8_92
    // symbols absent from the d3dx9_36 spec it aliases to).
    if (hit < 0 && strcmp(orig_mod, mod) != 0) hit = search(orig_mod);
    return hit;
}

// Module and symbol strings can originate in transient guest buffers.
static unsigned lookup_wide_mask(const char* module, const char* symbol) {
    unsigned wide = 0;
    lookup_generated_abi(module, symbol, nullptr, &wide);
    if (wide) return wide;
    // R11: httpapi u64 *_ID parameters (two guest slots each;
    // HTTPAPI_VERSION by value is one slot and stays narrow).
    if (mod_eq(module, "httpapi")) {
        if (sym_eq(symbol, "HttpCloseServerSession")) return 0x1;
        if (sym_eq(symbol, "HttpCreateUrlGroup")) return 0x1;
        if (sym_eq(symbol, "HttpCloseUrlGroup")) return 0x1;
        if (sym_eq(symbol, "HttpAddUrlToUrlGroup")) return 0x5;
        if (sym_eq(symbol, "HttpRemoveUrlFromUrlGroup")) return 0x1;
        if (sym_eq(symbol, "HttpReceiveHttpRequest")) return 0x2;
        if (sym_eq(symbol, "HttpSendHttpResponse")) return 0x2;
        if (sym_eq(symbol, "HttpCancelHttpRequest")) return 0x2;
        if (sym_eq(symbol, "HttpWaitForDisconnect")) return 0x2;
        if (sym_eq(symbol, "HttpSetUrlGroupProperty")) return 0x1;
        if (sym_eq(symbol, "HttpQueryUrlGroupProperty")) return 0x1;
        if (sym_eq(symbol, "HttpSetServerSessionProperty")) return 0x1;
        if (sym_eq(symbol, "HttpQueryServerSessionProperty")) return 0x1;
        if (sym_eq(symbol, "HttpReceiveRequestEntityBody")) return 0x2;
        if (sym_eq(symbol, "HttpSendResponseEntityBody")) return 0x2;
    }
    // run113: oleaut32 DATE doubles (parameter 0 is two guest slots).
    if (mod_eq(module, "oleaut32") &&
        (sym_eq(symbol, "VarBstrFromDate") || sym_eq(symbol, "#114") ||
         sym_eq(symbol, "VariantTimeToSystemTime") || sym_eq(symbol, "#185")))
        return 0x1;
    // R13 oleaut32 Var<X>From<Y>: a 64-bit source value is two guest
    // slots that rejoin into parameter 0.
    if (mod_eq(module, "oleaut32") && symbol &&
        strncmp(symbol, "Var", 3) == 0) {
        const char* from = strstr(symbol, "From");
        if (from) {
            const char* src = from + 4;
            if (!strcmp(src, "R8") || !strcmp(src, "Date") ||
                !strcmp(src, "Cy") || !strcmp(src, "I8") ||
                !strcmp(src, "UI8"))
                return 0x1;
        }
    }
    return wide;
}

// Modules whose entire export surface is __cdecl: the caller cleans the
// stack, so no pop is needed and no per-symbol entry can be mis-guessed.
// Steamworks' S_API exports carry no __stdcall, and msvcrt is the C runtime.
static int module_is_cdecl(const char* module) {
    if (module && strncasecmp(module, "api-ms-win-crt-", 15) == 0) return 1;
    return mod_eq(module, "steam_api") || mod_eq(module, "steam_api64") ||
           mod_eq(module, "steamworks_x64") ||
           mod_eq(module, "msvcrt") || mod_eq(module, "msvcr70") ||
           mod_eq(module, "msvcr71") || mod_eq(module, "msvcr80") ||
           mod_eq(module, "msvcr90") || mod_eq(module, "msvcr100") ||
           mod_eq(module, "msvcr110") || mod_eq(module, "msvcr120") ||
           mod_eq(module, "msvcr100d") || mod_eq(module, "msvcr110d") ||
           mod_eq(module, "msvcr120d") || mod_eq(module, "vcruntime140") ||
           mod_eq(module, "vcruntime140_1") || mod_eq(module, "vcruntime140_app") ||
           mod_eq(module, "vcruntime140_1_app") || mod_eq(module, "vcruntime140d") ||
           mod_eq(module, "ucrtbase") || mod_eq(module, "ucrtbased") ||
           mod_eq(module, "libcef") || mod_eq(module, "vx_sdk") ||
           mod_eq(module, "sdl") || mod_eq(module, "pthreadvc2") ||
           mod_eq(module, "libresample") ||  // run392 MUGEN modules
           mod_eq(module, "vivoxsdk");
}

static bool msvc_skip_qual_name(const char** pp, bool* is_fpos_out) {
    const char* p = *pp;
    bool first = true;
    while (*p) {
        if (*p == '@') {
            ++p;
            *pp = p;
            return true;
        }
        if (*p >= '0' && *p <= '9') {
            ++p;
            first = false;
            continue;
        }
        if (p[0] == '?' && p[1] == '$') {
            p += 2;
            const char* tname = p;
            while (*p && *p != '@') ++p;
            if (*p != '@') return false;
            if (is_fpos_out && first && (size_t)(p - tname) == 4 &&
                strncmp(tname, "fpos", 4) == 0) {
                *is_fpos_out = true;
            }
            ++p;
            int depth = 0;
            while (*p) {
                if (p[0] == '?' && p[1] == '$') { ++depth; p += 2; continue; }
                if (*p == '@') {
                    ++p;
                    if (depth == 0) break;
                    --depth;
                    continue;
                }
                ++p;
            }
            first = false;
            continue;
        }
        while (*p && *p != '@') ++p;
        if (*p != '@') return false;
        ++p;
        first = false;
    }
    return false;
}

static bool msvc_skip_type(const char** pp, int* slots_out, int* bslots,
                           int* nbref, bool store_bref, int depth);

static bool msvc_skip_fnptr(const char** pp, int depth) {
    if (depth > 16) return false;
    const char* p = *pp;
    if (*p != '6' && *p != '7' && *p != '8' && *p != '9') return false;
    ++p;
    if (*p != 'A' && *p != 'G' && *p != 'I' && *p != 'E' && *p != 'Q') return false;
    ++p;
    int dummy_b[10] = {0};
    int dummy_nb = 0;
    int dummy_s = 0;
    if (*p == 'X') ++p;
    else if (!msvc_skip_type(&p, &dummy_s, dummy_b, &dummy_nb, false, depth + 1))
        return false;
    if (*p == 'X') {
        ++p;
    } else if (*p == 'Z') {
        ++p;
        *pp = p;
        return true;
    } else {
        while (*p && *p != '@' && *p != 'Z') {
            if (!msvc_skip_type(&p, &dummy_s, dummy_b, &dummy_nb, false, depth + 1))
                return false;
        }
        if (*p == '@') ++p;
    }
    if (*p != 'Z') return false;
    *pp = p + 1;
    return true;
}

static bool msvc_skip_type(const char** pp, int* slots_out, int* bslots,
                           int* nbref, bool store_bref, int depth) {
    if (depth > 16) return false;
    const char* p = *pp;
    int dummy_b[10] = {0};
    int dummy_nb = 0;
    int dummy_s = 0;
    if (!*p) return false;

    if (*p >= '0' && *p <= '9') {
        int idx = *p - '0';
        *slots_out = (idx < *nbref) ? bslots[idx] : 1;
        *pp = p + 1;
        return true;
    }

    int slots = 1;
    bool complex = false;
    if (*p == '_') {
        ++p;
        if (!*p) return false;
        if (*p == 'J' || *p == 'K') slots = 2;
        ++p;
    } else if (*p == '$') {
        ++p;
        if (*p == '$' && p[1] == 'T') {
            p += 2;
        } else if (*p == '$' && (p[1] == 'Q' || p[1] == 'R' || p[1] == 'C')) {
            p += 2;
            if (!msvc_skip_type(&p, &dummy_s, dummy_b, &dummy_nb, false, depth + 1))
                return false;
        } else {
            return false;
        }
    } else {
        switch (*p++) {
        case 'C': case 'D': case 'E': case 'F': case 'G':
        case 'H': case 'I': case 'J': case 'K': case 'M':
            slots = 1;
            break;
        case 'N': case 'O':
            slots = 2;
            break;
        case 'P': case 'Q': case 'R': case 'S':
        case 'A': case 'B':
            complex = true;
            slots = 1;
            if (*p == '6' || *p == '7' || *p == '8' || *p == '9') {
                if (!msvc_skip_fnptr(&p, depth + 1)) return false;
            } else {
                if (*p == 'E' || *p == 'F' || *p == 'I') ++p; // __ptr64/__restrict
                if (!*p) return false;
                if (*p != 'A' && *p != 'B' && *p != 'C' && *p != 'D' && *p != 'X')
                    return false;
                if (*p != 'X') ++p;
                if (!msvc_skip_type(&p, &dummy_s, dummy_b, &dummy_nb, false, depth + 1))
                    return false;
            }
            break;
        case 'V': case 'U': case 'T': {
            complex = true;
            bool is_fpos = false;
            const char* nstart = p;
            if (!msvc_skip_qual_name(&p, &is_fpos)) return false;
            // MSVC encodes std::fpos<_Mbstatet> by-value parameter via backref digits
            // (e.g. "V32@" inside basic_streambuf::seekpos).
            if (!is_fpos && *nstart >= '0' && *nstart <= '9') is_fpos = true;
            slots = is_fpos ? 6 : 1;
            break;
        }
        case '?': {
            // ?A[VUT] return/param UDT or ?$... or CV-qualified ?A...
            complex = true;
            if (*p == 'A' || *p == 'B' || *p == 'C' || *p == 'D') ++p;
            if (!msvc_skip_type(&p, &slots, dummy_b, &dummy_nb, false, depth + 1))
                return false;
            break;
        }
        default:
            return false;
        }
    }
    if (store_bref && complex && *nbref < 10) {
        bslots[*nbref] = slots;
        (*nbref)++;
    }
    *slots_out = slots;
    *pp = p;
    return true;
}

static bool decode_msvc_mangled_abi(const char* sym, int* cdecl_out, int* nargs_out) {
    if (!sym || sym[0] != '?') return false;

    // Fast exact checks for common global operators & truncated STL prefixes.
    if (strcmp(sym, "??2@YAPAXI@Z") == 0 || strcmp(sym, "??_U@YAPAXI@Z") == 0 ||
        strcmp(sym, "??3@YAXPAX@Z") == 0 || strcmp(sym, "??_V@YAXPAX@Z") == 0) {
        if (cdecl_out) *cdecl_out = 1;
        if (nargs_out) *nargs_out = 1;
        return true;
    }
    if (strcmp(sym, "??3@YAXPAXI@Z") == 0 || strcmp(sym, "??_V@YAXPAXI@Z") == 0) {
        if (cdecl_out) *cdecl_out = 1;
        if (nargs_out) *nargs_out = 2;
        return true;
    }
    if (strncmp(sym, "?seekpos@?$basic_streambuf", 26) == 0) {
        if (cdecl_out) *cdecl_out = 0;
        if (nargs_out) *nargs_out = 8;
        return true;
    }

    const size_t len = strlen(sym);
    for (int i = (int)len - 2; i >= 1; --i) {
        const char* pos = nullptr;
        if (sym[i] == '@' && sym[i + 1] == '@') {
            pos = sym + i + 2;
        } else if (sym[1] == '?' && i >= 2 && sym[i - 1] != '@' &&
                   sym[i] == '@' && sym[i + 1] == 'Y') {
            pos = sym + i + 1;
        }
        if (!pos || !*pos) continue;

        int is_cdecl = -1;
        int is_varargs = 0;
        const char* p = pos;
        char c0 = p[0];
        if (c0 == 'Y' || c0 == 'C' || c0 == 'K' || c0 == 'S') {
            char cc = p[1];
            if (cc == 'A') is_cdecl = 1;
            else if (cc == 'G' || cc == 'I' || cc == 'Q') is_cdecl = 0;
            else continue;
            p += 2;
        } else if (strchr("ABEFIJMNOQRUV", c0) && p[1] && p[2] &&
                   (p[1] == 'A' || p[1] == 'B' || p[1] == 'C' || p[1] == 'D')) {
            char cc = p[2];
            if (cc == 'A') is_cdecl = 1;
            else if (cc == 'E' || cc == 'G' || cc == 'I' || cc == 'Q') is_cdecl = 0;
            else continue;
            p += 3;
        } else {
            continue;
        }

        int nargs = 0;
        if (*p == '@') {
            // Constructor/destructor: no return type, wait right after @ comes args!
            ++p;
        } else if (*p == 'X') {
            ++p;
        } else if (p[0] == '?' && (p[1] == 'A' || p[1] == 'B' || p[1] == 'C' || p[1] == 'D') &&
                   (p[2] == 'V' || p[2] == 'U' || p[2] == 'T')) {
            // Returning a UDT by value passes hidden sret pointer on stack.
            ++nargs;
            int dummy_b[10] = {0}, dummy_nb = 0, dummy_s = 0;
            if (!msvc_skip_type(&p, &dummy_s, dummy_b, &dummy_nb, false, 0)) continue;
        } else {
            int dummy_b[10] = {0}, dummy_nb = 0, dummy_s = 0;
            if (!msvc_skip_type(&p, &dummy_s, dummy_b, &dummy_nb, false, 0)) continue;
        }

        int bslots[10] = {0};
        int nbref = 0;
        if (*p == 'X') {
            ++p;
        } else {
            while (*p && *p != '@' && *p != 'Z') {
                int s = 0;
                if (!msvc_skip_type(&p, &s, bslots, &nbref, true, 0)) {
                    p = nullptr;
                    break;
                }
                nargs += s;
            }
            if (!p) continue;
            if (*p == '@') {
                ++p;
            } else if (*p == 'Z') {
                is_varargs = 1;
                is_cdecl = 1;
            }
        }
        if (*p == 'Z' && p[1] == '\0') {
            if (cdecl_out) *cdecl_out = is_varargs ? 1 : is_cdecl;
            if (nargs_out) *nargs_out = nargs;
            return true;
        }
    }
    return false;
}

// ---- Argument count database for common Windows APIs ----
static bool x86_toolhelp_module_export(const char* module, const char* symbol) {
    return symbol && strncmp(symbol, "Module32", 8) == 0 && x86_kernel_module(module) &&
        (sym_eq(symbol, "Module32First") || sym_eq(symbol, "Module32Next") ||
         sym_eq(symbol, "Module32FirstA") || sym_eq(symbol, "Module32NextA") ||
         sym_eq(symbol, "Module32FirstW") || sym_eq(symbol, "Module32NextW"));
}

// Maps "module!symbol" -> number of arguments (for __stdcall)
static int x86_msvcp_math_arg_count(const char* module, const char* symbol) {
    if (!symbol || (!mod_eq(module, "msvcp140") && !mod_eq(module, "msvcp140_app"))) return -1;
    if (sym_eq(symbol, "_Dtest") || sym_eq(symbol, "_FDtest") || sym_eq(symbol, "_LDtest")) return 1;
    if (sym_eq(symbol, "_FCosh") || sym_eq(symbol, "_FSinh")) return 2;
    if (sym_eq(symbol, "_Cosh") || sym_eq(symbol, "_LCosh") ||
        sym_eq(symbol, "_Sinh") || sym_eq(symbol, "_LSinh")) return 4;
    return -1;
}

static int lookup_arg_count(const char* module, const char* symbol) {
    if (int words = trt_legacy_slots(module, symbol); words >= 0) return words;
    if (x86_msvcp_clock(module, symbol)) return 0;
    if (module && mod_eq(module, "msvcr100"))
        if (const auto* method = trt_pe32_find_vc10_exception(symbol, true))
            return method->stack_words;
    if (const int n = x86_msvcp_math_arg_count(module, symbol); n >= 0) return n;
    const char* module_in = module;  // before the alias rewrites below
    // Lane 10: api-ms/ext-ms contracts answer with the implementing DLL's ABI.
    char apiset_buf[64];
    if (module && trt_apiset_is_contract(module)) {
        const char* bare_contract = module;
        char cbuf[96];
        size_t clen = strcspn(module, ".");
        if (clen > 0 && clen < sizeof(cbuf)) {
            memcpy(cbuf, module, clen);
            cbuf[clen] = 0;
            bare_contract = cbuf;
        }
        const char* resolved = abi_apiset_target(bare_contract, apiset_buf, sizeof(apiset_buf));
        if (resolved != bare_contract) module = resolved;
    }
    if (symbol) {
        int launcher_arity = -1;
        if (sym_eq(symbol, "CreateProcessA") || sym_eq(symbol, "CreateProcessW")) launcher_arity = 10;
        else if (sym_eq(symbol, "WaitForSingleObjectEx")) launcher_arity = 3;
        else if (sym_eq(symbol, "WaitForSingleObject") || sym_eq(symbol, "GetExitCodeProcess"))
            launcher_arity = 2;
        else if (sym_eq(symbol, "CloseHandle") || sym_eq(symbol, "SetLastError")) launcher_arity = 1;
        else if (sym_eq(symbol, "GetLastError")) launcher_arity = 0;
        if (launcher_arity >= 0 && x86_kernel_module(module)) return launcher_arity;
        if (sym_eq(symbol, "_gmtime64_s") && !mod_eq(module, "msvcrt") &&
            strncasecmp(module, "msvcr", 5) == 0) return 2;
        if (x86_ansi_crt(module) || (module && strncasecmp(module, "vcruntime", 9) == 0)) {
            if (sym_eq(symbol, "strlen") || sym_eq(symbol, "wcslen") ||
                sym_eq(symbol, "_strdup") || sym_eq(symbol, "strdup")) return 1;
            if (sym_eq(symbol, "strcpy") || sym_eq(symbol, "strcat") ||
                sym_eq(symbol, "strcmp") || sym_eq(symbol, "_stricmp") ||
                sym_eq(symbol, "_strcmpi") ||
                sym_eq(symbol, "stricmp") || sym_eq(symbol, "strchr") ||
                sym_eq(symbol, "strrchr") || sym_eq(symbol, "strstr") ||
                sym_eq(symbol, "strpbrk") || sym_eq(symbol, "wcscpy") ||
                sym_eq(symbol, "wcscat") || sym_eq(symbol, "wcscmp") ||
                sym_eq(symbol, "_wcsicmp") || sym_eq(symbol, "wcsicmp") ||
                sym_eq(symbol, "wcschr") || sym_eq(symbol, "wcsrchr") ||
                sym_eq(symbol, "wcsstr")) return 2;
            if (sym_eq(symbol, "strncpy") || sym_eq(symbol, "strncat") ||
                sym_eq(symbol, "strncmp") || sym_eq(symbol, "_strnicmp") ||
                sym_eq(symbol, "strnicmp") || sym_eq(symbol, "memcpy") ||
                sym_eq(symbol, "memmove") || sym_eq(symbol, "memset") ||
                sym_eq(symbol, "memchr") || sym_eq(symbol, "memcmp") ||
                sym_eq(symbol, "wcsncpy") || sym_eq(symbol, "wcsncmp") ||
                sym_eq(symbol, "_wcsnicmp") || sym_eq(symbol, "wcsnicmp")) return 3;
        }
        if (x86_kernel_module(module)) {
            if (sym_eq(symbol, "lstrlenA") || sym_eq(symbol, "lstrlenW") ||
                sym_eq(symbol, "IsBadCodePtr")) return 1;
            if (sym_eq(symbol, "lstrcpyA") || sym_eq(symbol, "lstrcpyW") ||
                sym_eq(symbol, "lstrcatA") || sym_eq(symbol, "lstrcatW") ||
                sym_eq(symbol, "lstrcmpA") || sym_eq(symbol, "lstrcmpW") ||
                sym_eq(symbol, "lstrcmpiA") || sym_eq(symbol, "lstrcmpiW") ||
                sym_eq(symbol, "IsBadReadPtr") || sym_eq(symbol, "IsBadWritePtr") ||
                sym_eq(symbol, "IsBadStringPtrA") || sym_eq(symbol, "IsBadStringPtrW")) return 2;
            if (sym_eq(symbol, "lstrcpynA") || sym_eq(symbol, "lstrcpynW") ||
                sym_eq(symbol, "GetLongPathNameA") || sym_eq(symbol, "GetLongPathNameW") ||
                sym_eq(symbol, "GetShortPathNameA") || sym_eq(symbol, "GetShortPathNameW")) return 3;
            if (sym_eq(symbol, "WriteConsoleOutputAttribute")) return 5;
        }
        if (x86_toolhelp_module_export(module, symbol)) return 2;
        const char* at = strrchr(symbol, '@');
        if (at && at > symbol && at[1] >= '0' && at[1] <= '9') {
            int bytes = atoi(at + 1);
            if (bytes >= 0 && (bytes % 4) == 0) {
                return bytes / 4;
            }
        }
    }
    // winmmbase.dll is the api-set that backs winmm. Same functions, same
    // calling conventions, so every arity answer must apply to both names -
    // otherwise a PE32 title importing winmmbase gets the 4-argument guess.
    if (module && (strcasecmp(module, "winmmbase") == 0 ||
                   strcasecmp(module, "winmmbase.dll") == 0))
        module = "winmm";
    // api-ms-win-core-version-l1-1-* is the api-set alias of version.dll;
    // give it the same arity answers (bridge_version registers all three).
    if (module && strncasecmp(module, "api-ms-win-core-version", 23) == 0)
        module = "version";
    // kernelbase is the implementation module behind kernel32; the arity
    // table is keyed on kernel32, so consult it for kernelbase too.
    if (module && (strcasecmp(module, "kernelbase") == 0 ||
                   strcasecmp(module, "kernelbase.dll") == 0))
        module = "kernel32";
    // wsock32 forwards WinSock1 calls to ws2_32; dstoragecore backs dstorage.
    if (module && (strcasecmp(module, "wsock32") == 0 ||
                   strcasecmp(module, "wsock32.dll") == 0))
        module = "ws2_32";
    if (module && (strcasecmp(module, "dstoragecore") == 0 ||
                   strcasecmp(module, "dstoragecore.dll") == 0))
        module = "dstorage";
    // Module aliases: single canonical ABI table for equivalent Win32/middleware DLL names.
    if (module && (strcasecmp(module, "sechost") == 0 ||
                   strcasecmp(module, "sechost.dll") == 0))
        module = "advapi32";
    if (module && strncasecmp(module, "api-ms-win-core-winrt", 21) == 0)
        module = "combase";
    if (module && (strcasecmp(module, "d3d12core") == 0 ||
                   strcasecmp(module, "d3d12core.dll") == 0))
        module = "d3d12";
    if (module && (strcasecmp(module, "fmodl") == 0 || strcasecmp(module, "fmodl.dll") == 0 ||
                   strcasecmp(module, "fmodex") == 0 || strcasecmp(module, "fmodex.dll") == 0 ||
                   strcasecmp(module, "fmodex64") == 0 || strcasecmp(module, "fmodex64.dll") == 0 ||
                   strcasecmp(module, "fmodstudio") == 0 || strcasecmp(module, "fmodstudio.dll") == 0 ||
                   strcasecmp(module, "fmodstudiol") == 0 || strcasecmp(module, "fmodstudiol.dll") == 0))
        module = "fmod";
    if (module && (strcasecmp(module, "bink2w32") == 0 || strcasecmp(module, "bink2w32.dll") == 0 ||
                   strcasecmp(module, "bink2w64") == 0 || strcasecmp(module, "bink2w64.dll") == 0 ||
                   strcasecmp(module, "binkw32") == 0 || strcasecmp(module, "binkw32.dll") == 0 ||
                   strcasecmp(module, "binkw64") == 0 || strcasecmp(module, "binkw64.dll") == 0))
        module = "bink";
    if (module && (strcasecmp(module, "aksoundengine") == 0 || strcasecmp(module, "aksoundengine.dll") == 0 ||
                   strcasecmp(module, "aksoundenginep") == 0 || strcasecmp(module, "aksoundenginep.dll") == 0 ||
                   strcasecmp(module, "akmemorymgr") == 0 || strcasecmp(module, "akmemorymgr.dll") == 0 ||
                   strcasecmp(module, "akstreammgr") == 0 || strcasecmp(module, "akstreammgr.dll") == 0 ||
                   strcasecmp(module, "akmusicengine") == 0 || strcasecmp(module, "akmusicengine.dll") == 0 ||
                   strcasecmp(module, "ak::soundengine") == 0 || strcasecmp(module, "ak::soundengine.dll") == 0))
        module = "wwise";
    if (module && strncasecmp(module, "eossdk-win", 10) == 0)
        module = "eos";
    if (module && (strcasecmp(module, "galaxy64") == 0 || strcasecmp(module, "galaxy64.dll") == 0 ||
                   strcasecmp(module, "galaxy") == 0 || strcasecmp(module, "galaxy.dll") == 0))
        module = "galaxy";
    if (module && (strcasecmp(module, "vivoxsdk") == 0 ||
                   strcasecmp(module, "vivoxsdk.dll") == 0))
        module = "vx_sdk";
    if (module && (strcasecmp(module, "playfabservices") == 0 ||
                   strcasecmp(module, "playfabservices.dll") == 0))
        module = "playfabcore";
    if (module && (strcasecmp(module, "mss32") == 0 || strcasecmp(module, "mss32.dll") == 0 ||
                   strcasecmp(module, "mss64") == 0 || strcasecmp(module, "mss64.dll") == 0 ||
                   strcasecmp(module, "miles") == 0 || strcasecmp(module, "miles.dll") == 0))
        module = "mss32";
    if (module && (strcasecmp(module, "mfplat") == 0 || strcasecmp(module, "mfplat.dll") == 0 ||
                   strcasecmp(module, "mf") == 0 || strcasecmp(module, "mf.dll") == 0 ||
                   strcasecmp(module, "mfreadwrite") == 0 || strcasecmp(module, "mfreadwrite.dll") == 0))
        module = "mf";

    // ---- General table (module, symbol, stdcall arg count) ----
    struct arg_ent { const char* mod; const char* sym; int n; };
    static const arg_ent k_args[] = {
        // kernel32
        {"kernel32","GetModuleHandleA",1},{"kernel32","GetModuleHandleW",1},
        {"kernel32","GetProcAddress",2},{"kernel32","LoadLibraryA",1},
        {"kernel32","LoadLibraryW",1},{"kernel32","LoadLibraryExA",3},
        {"kernel32","LoadLibraryExW",3},{"kernel32","FreeLibrary",1},
        {"kernel32","CreateFileA",7},{"kernel32","CreateFileW",7},
        {"kernel32","ReadFile",5},{"kernel32","WriteFile",5},
        {"kernel32","CloseHandle",1},{"kernel32","GetFileSize",2},
        {"kernel32","GetFileSizeEx",2},{"kernel32","SetFilePointer",4},
        {"kernel32","SetFilePointerEx",4},{"kernel32","VirtualAlloc",4},
        {"kernel32","VirtualFree",3},{"kernel32","VirtualProtect",4},
        {"kernel32","VirtualQuery",3},{"kernel32","HeapAlloc",3},
        {"kernel32","HeapFree",3},{"kernel32","HeapCreate",3},
        {"kernel32","HeapDestroy",1},{"kernel32","HeapReAlloc",4},
        {"kernel32","HeapSize",3},{"kernel32","GetProcessHeap",0},
        {"kernel32","GetLastError",0},{"kernel32","SetLastError",1},
        {"kernel32","GetCommandLineA",0},{"kernel32","GetCommandLineW",0},
        {"kernel32","ExitProcess",1},{"kernel32","GetCurrentProcess",0},
        {"kernel32","GetCurrentThread",0},{"kernel32","GetCurrentThreadId",0},
        {"kernel32","GetCurrentProcessId",0},{"kernel32","Sleep",1},
        {"kernel32","SleepEx",2},{"kernel32","GetTickCount",0},
        {"kernel32","GetTickCount64",0},{"kernel32","QueryPerformanceCounter",1},
        // Time / locale / startup. These were missing and fell through to the
        // 4-arg default, so a 1-arg stdcall (GetSystemTimeAsFileTime) popped
        // 12 extra bytes off the guest stack. OpenTTD lost its return address
        // there and jumped to 0x0000B5E3 right after QueryPerformanceCounter.
        {"kernel32","GetSystemTimeAsFileTime",1},{"kernel32","GetSystemTime",1},
        {"kernel32","GetLocalTime",1},{"kernel32","FileTimeToSystemTime",2},
        {"kernel32","SystemTimeToFileTime",2},{"kernel32","CompareFileTime",2},
        {"kernel32","GetTimeZoneInformation",1},{"kernel32","FileTimeToLocalFileTime",2},
        {"kernel32","GetSystemTimeAsFileTime",1},{"kernel32","QueryPerformanceFrequency",1},
        {"kernel32","GetVersion",0},{"kernel32","GetVersionExA",1},
        {"kernel32","GetVersionExW",1},{"kernel32","IsDebuggerPresent",0},
        {"kernel32","SetUnhandledExceptionFilter",1},{"kernel32","UnhandledExceptionFilter",1},
        {"kernel32","GetStartupInfoA",1},{"kernel32","GetStartupInfoW",1},
        {"kernel32","GetStdHandle",1},{"kernel32","SetStdHandle",2},
        {"kernel32","GetACP",0},{"kernel32","GetOEMCP",0},
        {"kernel32","IsValidCodePage",1},{"kernel32","GetCPInfo",2},
        {"kernel32","GetCPInfoExW",3},{"kernel32","GetCPInfoExA",3},
        {"kernel32","GetLocaleInfoA",4},{"kernel32","GetLocaleInfoW",4},
        // Localization api-set entry points OpenTTD resolves by hand. A wrong
        // arity here is fatal, not cosmetic: the 4-arg default popped 12 bytes
        // too many off IsValidLocaleName's stack and the CRT returned into
        // stack data (EIP=0x001FFF3A, executed as 0xEA).
        {"kernel32","GetLocaleInfoEx",4},{"kernel32","IsValidLocale",2},
        {"kernel32","IsValidLocaleName",1},{"kernel32","LocaleNameToLCID",2},
        {"kernel32","LCIDToLocaleName",4},
        {"kernel32","TlsAlloc",0},{"kernel32","TlsFree",1},
        {"kernel32","TlsGetValue",1},{"kernel32","TlsSetValue",2},
        // Fiber-local storage has the same shape as TLS. Without these the
        // 4-arg default shifted the guest stack 8 bytes on every FlsSetValue.
        {"kernel32","FlsAlloc",1},{"kernel32","FlsFree",1},
        {"kernel32","FlsGetValue",1},{"kernel32","FlsGetValue2",1},
        {"kernel32","FlsSetValue",2},
        {"kernel32","lstrlenA",1},{"kernel32","lstrlenW",1},
        {"kernel32","lstrcpyA",2},{"kernel32","lstrcpyW",2},
        {"kernel32","lstrcatA",2},{"kernel32","lstrcatW",2},
        {"kernel32","lstrcpynA",3},{"kernel32","lstrcpynW",3},
        {"kernel32","GetLongPathNameA",3},{"kernel32","GetLongPathNameW",3},
        {"kernel32","GetShortPathNameA",3},{"kernel32","GetShortPathNameW",3},
        {"kernel32","GetPrivateProfileStringA",6},
        {"kernel32","GetPrivateProfileStringW",6},
        {"kernel32","WritePrivateProfileStringA",4},
        {"kernel32","WritePrivateProfileStringW",4},
        {"kernel32","GetPrivateProfileIntA",4},
        {"kernel32","GetPrivateProfileIntW",4},
        {"user32","LoadBitmapA",2},{"user32","LoadBitmapW",2},
        {"user32","UnloadKeyboardLayout",1},
        {"user32","ExitWindowsEx",2},
        {"comctl32","ImageList_AddMasked",3},
        {"kernel32","MultiByteToWideChar",6},{"kernel32","WideCharToMultiByte",8},
        {"kernel32","LocalAlloc",2},{"kernel32","LocalFree",1},
        {"kernel32","GlobalAlloc",2},{"kernel32","GlobalFree",1},
        {"kernel32","GlobalLock",1},{"kernel32","GlobalUnlock",1},
        {"kernel32","GetSystemInfo",1},{"kernel32","GetSystemDirectoryA",2},
        {"kernel32","GetWindowsDirectoryA",2},{"kernel32","GetTempPathA",2},
        {"kernel32","SetCurrentDirectoryA",1},{"kernel32","GetCurrentDirectoryA",2},
        {"kernel32","GetEnvironmentVariableA",3},{"kernel32","SetEnvironmentVariableA",2},
        {"kernel32","GetEnvironmentStrings",0},{"kernel32","FreeEnvironmentStringsA",1},
        {"kernel32","FindFirstFileA",2},{"kernel32","FindNextFileA",2},
        {"kernel32","FindClose",1},{"kernel32","CreateDirectoryA",2},
        {"kernel32","MoveFileA",2},{"kernel32","GetFileAttributesA",1},
        {"kernel32","SetFileAttributesA",2},{"kernel32","GetFileType",1},
        {"kernel32","FlushFileBuffers",1},{"kernel32","SetEndOfFile",1},
        {"kernel32","QueryPerformanceFrequency",1},
        {"kernel32","InitializeCriticalSection",1},
        {"kernel32","InitializeCriticalSectionAndSpinCount",2},
        // Reached through LoadLibraryExW("api-ms-win-core-synch-l1-2-0") +
        // GetProcAddress by the MSVC CRT (and OpenTTD's initterm loop). Each
        // one bound as an api-set name would be a NAMED GAP and drift the
        // stack; they are bound under the resolved kernel32 name instead.
        {"kernel32","InitializeCriticalSectionEx",3},
        {"kernel32","InitializeSListHead",1},
        {"kernel32","GetSystemTimePreciseAsFileTime",1},
        {"kernel32","EncodePointer",1},{"kernel32","DecodePointer",1},
        {"kernel32","RtlCaptureContext",1},
        {"kernel32","GetCurrentProcessorNumber",0},
        {"kernel32","GetActiveProcessorCount",1},
        {"kernel32","SetThreadStackGuarantee",1},
        {"kernel32","GetThreadTimes",5},{"kernel32","GetProcessTimes",5},
        {"kernel32","QueryThreadCycleTime",2},
        {"kernel32","GetProcessAffinityMask",3},
        {"kernel32","SetProcessAffinityMask",2},
        {"kernel32","GetFileInformationByHandleEx",4},
        {"kernel32","InitializeProcThreadAttributeList",4},
        {"kernel32","UpdateProcThreadAttribute",7},
        {"kernel32","EnterCriticalSection",1},{"kernel32","LeaveCriticalSection",1},
        {"kernel32","DeleteCriticalSection",1},{"kernel32","TryEnterCriticalSection",1},
        {"kernel32","CreateEventA",4},{"kernel32","CreateEventW",4},
        {"kernel32","OpenEventA",3},{"kernel32","OpenEventW",3},
        {"kernel32","SetEvent",1},{"kernel32","ResetEvent",1},
        {"kernel32","WaitForSingleObject",2},{"kernel32","WaitForMultipleObjects",4},
        {"kernel32","CreateThread",6},{"kernel32","ExitThread",1},
        {"kernel32","CreateRemoteThread",7},
        {"kernel32","CreateRemoteThreadEx",8},
        {"kernel32","GetComputerNameExW",3},{"kernel32","GetComputerNameExA",3},
        {"kernel32","QueryDosDeviceW",3},{"kernel32","QueryDosDeviceA",3},
        {"kernel32","GetExitCodeThread",2},{"kernel32","TerminateThread",2},
        {"kernel32","SetThreadPriority",2},{"kernel32","GetThreadPriority",1},
        {"kernel32","SuspendThread",1},{"kernel32","ResumeThread",1},
        {"kernel32","GetModuleFileNameA",3},{"kernel32","GetModuleFileNameW",3},
        {"kernel32","GetEnvironmentVariableA",3},{"kernel32","GetEnvironmentVariableW",3},
        {"kernel32","SetEnvironmentVariableA",2},{"kernel32","SetEnvironmentVariableW",2},
        {"kernel32","MultiByteToWideChar",6},{"kernel32","WideCharToMultiByte",8},
        {"kernel32","GetStdHandle",1},{"kernel32","SetStdHandle",2},
        {"kernel32","WriteConsoleA",5},{"kernel32","WriteConsoleW",5},
        {"kernel32","WriteConsoleInputA",4},{"kernel32","WriteConsoleInputW",4},
        {"kernel32","ReadConsoleA",5},{"kernel32","ReadConsoleW",5},
        {"kernel32","GetConsoleMode",2},{"kernel32","SetConsoleMode",2},
        {"kernel32","GetSystemInfo",1},{"kernel32","GlobalMemoryStatus",1},
        {"kernel32","GlobalMemoryStatusEx",1},{"kernel32","GetVersionExA",1},
        {"kernel32","GetVersionExW",1},{"kernel32","IsDebuggerPresent",0},
        {"kernel32","OutputDebugStringA",1},{"kernel32","OutputDebugStringW",1},
        {"kernel32","RaiseException",4},{"kernel32","UnhandledExceptionFilter",1},
        {"kernel32","SetUnhandledExceptionFilter",1},{"kernel32","TerminateProcess",2},
        {"kernel32","RtlMoveMemory",3},{"kernel32","RtlZeroMemory",2},
        {"kernel32","RtlFillMemory",3},
        // ntdll: the Rtl* primitives bridge_ntdll registers under the ntdll
        // name (Bun/WebKit startup futexes and JIT unwind tables). api-set
        // imports forward here, and the trap binds the resolved name, so the
        // arity answer must be keyed on ntdll or a PE32 title guesses.
        {"ntdll","RtlWaitOnAddress",4},
        {"ntdll","RtlWakeAddressSingle",1},
        {"ntdll","RtlWakeAddressAll",1},
        {"ntdll","RtlAddGrowableFunctionTable",6},
        {"ntdll","RtlDeleteGrowableFunctionTable",1},
        {"ntdll","RtlGrowFunctionTable",2},
        {"ntdll","RtlCaptureStackBackTrace",4},
        {"kernel32","CreateFileMappingA",6},
        {"kernel32","CreateFileMappingW",6},{"kernel32","MapViewOfFile",5},
        {"kernel32","UnmapViewOfFile",1},{"kernel32","FlushViewOfFile",2},
        {"kernel32","OpenFileMappingA",3},{"kernel32","FindFirstFileA",2},
        {"kernel32","FindFirstFileW",2},{"kernel32","FindNextFileA",2},
        {"kernel32","FindNextFileW",2},{"kernel32","FindClose",1},
        {"kernel32","CreateDirectoryA",2},{"kernel32","CreateDirectoryW",2},
        {"kernel32","RemoveDirectoryA",1},{"kernel32","DeleteFileA",1},
        {"kernel32","DeleteFileW",1},{"kernel32","CopyFileA",3},
        {"kernel32","MoveFileA",2},{"kernel32","SetFileAttributesA",2},
        {"kernel32","GetFileAttributesA",1},{"kernel32","GetFileAttributesW",1},
        {"kernel32","GetTempPathA",2},{"kernel32","GetTempPathW",2},
        {"kernel32","GetFullPathNameA",4},{"kernel32","GetFullPathNameW",4},
        {"kernel32","SetCurrentDirectoryA",1},{"kernel32","GetCurrentDirectoryA",2},
        {"kernel32","SetThreadAffinityMask",2},{"kernel32","GetSystemTimes",3},
        {"kernel32","CreateMutexA",3},{"kernel32","CreateMutexW",3},
        {"kernel32","ReleaseMutex",1},{"kernel32","DuplicateHandle",7},
        {"kernel32","GetHandleInformation",2},{"kernel32","SetHandleInformation",3},
        {"kernel32","FileTimeToSystemTime",2},{"kernel32","GetSystemTime",1},
        {"kernel32","GetLocalTime",1},{"kernel32","SystemTimeToFileTime",2},
        {"kernel32","TlsAlloc",0},{"kernel32","TlsFree",1},
        {"kernel32","TlsGetValue",1},{"kernel32","TlsSetValue",2},
        {"kernel32","InterlockedIncrement",1},{"kernel32","InterlockedDecrement",1},
        {"kernel32","InterlockedExchange",2},{"kernel32","InterlockedCompareExchange",3},
        {"kernel32","InterlockedExchangeAdd",2},{"kernel32","InterlockedAdd",2},
        {"kernel32","lstrlenA",1},{"kernel32","lstrlenW",1},
        {"kernel32","lstrcpyA",2},{"kernel32","lstrcpyW",2},
        {"kernel32","GetACP",0},{"kernel32","GetOEMCP",0},
        {"kernel32","IsProcessorFeaturePresent",1},
        // user32
        {"user32","MessageBoxA",4},{"user32","MessageBoxW",4},
        {"user32","RegisterClassA",1},{"user32","RegisterClassW",1},
        {"user32","RegisterClassExA",1},{"user32","RegisterClassExW",1},
        {"user32","UnregisterClassA",2},{"user32","UnregisterClassW",2},
        {"user32","CreateWindowExA",12},{"user32","CreateWindowExW",12},
        {"user32","DestroyWindow",1},{"user32","ShowWindow",2},
        {"user32","UpdateWindow",1},{"user32","GetMessageA",4},
        {"user32","GetMessageW",4},{"user32","PeekMessageA",5},
        {"user32","PeekMessageW",5},{"user32","TranslateMessage",1},
        {"user32","DispatchMessageA",1},{"user32","DispatchMessageW",1},
        {"user32","DefWindowProcA",4},{"user32","DefWindowProcW",4},
        {"user32","PostQuitMessage",1},{"user32","PostMessageA",4},
        {"user32","PostMessageW",4},{"user32","MsgWaitForMultipleObjects",5},
        {"user32","MsgWaitForMultipleObjectsEx",5},{"user32","SendMessageA",4},
        {"user32","SendMessageW",4},{"user32","LoadIconA",2},
        {"user32","LoadIconW",2},{"user32","LoadCursorA",2},
        {"user32","LoadCursorW",2},{"user32","GetDC",1},
        {"user32","ReleaseDC",2},{"user32","BeginPaint",2},
        {"user32","EndPaint",2},{"user32","GetClientRect",2},
        {"user32","GetWindowRect",2},{"user32","SetWindowTextA",2},
        {"user32","SetWindowTextW",2},{"user32","GetWindowTextA",3},
        {"kernel32","GetPrivateProfileSectionNamesW",3},
        {"gdi32","CreateHalftonePalette",1},{"gdi32","GetClipRgn",2},
        {"user32","GetScrollInfo",3},{"user32","SetScrollInfo",4},
        {"user32","GetScrollPos",2},{"user32","SetScrollPos",4},
        {"user32","SetScrollRange",5},{"user32","GetWindowInfo",2},
        {"user32","SetLastErrorEx",2},{"user32","ScrollWindow",5},
        {"user32","ChangeClipboardChain",2},{"user32","SetClipboardViewer",1},
        {"user32","GetMenuState",3},{"user32","GetMenuItemID",2},
        {"user32","GetMenuStringW",5},{"user32","LoadMenuIndirectW",1},
        {"user32","DialogBoxIndirectParamA",5},{"user32","OemToCharA",2},
        {"user32","GetTabbedTextExtentW",5},{"user32","TranslateMDISysAccel",2},
        {"user32","TabbedTextOutA",8},{"user32","TabbedTextOutW",8},
        {"user32","GetTabbedTextExtentA",5},
        {"user32","DrawTextExW",6},{"user32","DrawTextExA",6},
        {"user32","DrawEdge",4},{"user32","DrawFocusRect",2},{"user32","GetDlgCtrlID",1},
        {"user32","GetWindowTextW",3},{"user32","GetWindowLongA",2},
        {"user32","GetWindowLongW",2},{"user32","SetWindowLongA",3},
        {"user32","SetWindowLongW",3},{"user32","InvalidateRect",3},
        {"user32","GetSystemMetrics",1},{"user32","SetTimer",4},
        {"user32","KillTimer",2},{"user32","GetKeyState",1},
        {"user32","GetAsyncKeyState",1},{"user32","GetKeyboardState",1},
        {"user32","SetKeyboardState",1},{"user32","MapVirtualKeyA",2},
        {"user32","MapVirtualKeyW",2},{"user32","GetCursorPos",1},
        {"user32","SetCursorPos",2},{"user32","ShowCursor",1},
        {"user32","ClipCursor",1},{"user32","SetCapture",1},
        {"user32","ReleaseCapture",0},{"user32","GetForegroundWindow",0},
        {"user32","SetForegroundWindow",1},{"user32","IsWindow",1},
        {"user32","IsWindowVisible",1},{"user32","WINNLSEnableIME",2},{"user32","FindWindowA",2},
        {"user32","FindWindowW",2},{"user32","AdjustWindowRect",3},
        {"user32","AdjustWindowRectEx",4},{"user32","wsprintfA",2},
        {"user32","wsprintfW",2},
        {"user32","wvsprintfA",3},
        {"user32","wvsprintfW",3},{"user32","GetDesktopWindow",0},
        {"user32","SystemParametersInfo",4},
        {"user32","SystemParametersInfoW",4},
        {"user32","SystemParametersInfoA",4},
        {"user32","SystemParametersInfoForDpi",5},
        // gdi32
        {"gdi32","CreateCompatibleDC",1},{"gdi32","DeleteDC",1},
        {"gdi32","SelectObject",2},{"gdi32","DeleteObject",1},
        {"gdi32","CreateSolidBrush",1},{"gdi32","CreatePen",3},
        {"gdi32","TextOutA",5},{"gdi32","TextOutW",5},
        {"gdi32","BitBlt",9},{"gdi32","StretchBlt",11},
        {"gdi32","GetStockObject",1},{"gdi32","SetBkMode",2},
        {"gdi32","SetTextColor",2},{"gdi32","CreateFontA",14},
        {"gdi32","CreateFontW",14},{"gdi32","CreateFontIndirectA",1},
        {"gdi32","GetDeviceCaps",2},{"gdi32","SetPixel",4},
        {"gdi32","GetPixel",3},{"gdi32","Rectangle",5},
        {"gdi32","FillRect",3},{"gdi32","GetObjectA",3},
        {"gdi32","SetDCBrushColor",2},{"gdi32","SetDCPenColor",2},
        {"gdi32","Arc",9},{"gdi32","Pie",9},{"gdi32","Chord",9},
        // GDI paths: recording, replay and clip selection
        {"gdi32","BeginPath",1},{"gdi32","EndPath",1},{"gdi32","AbortPath",1},
        {"gdi32","CloseFigure",1},{"gdi32","GetPath",4},
        {"gdi32","FlattenPath",1},{"gdi32","WidenPath",1},
        {"gdi32","StrokePath",1},{"gdi32","FillPath",1},
        {"gdi32","StrokeAndFillPath",1},{"gdi32","SelectClipPath",2},
        {"gdi32","SetPolyFillMode",2},{"gdi32","GetPolyFillMode",1},
        {"gdi32","PathToRegion",1},{"gdi32","PolylineTo",3},
        {"gdi32","PolyBezier",3},{"gdi32","PolyBezierTo",3},
        // R17 gdi honesty slice
        {"gdi32","MaskBlt",12},
        {"gdi32","PlgBlt",10},
        {"gdi32","FloodFill",4},
        {"gdi32","ExtFloodFill",5},
        {"gdi32","AngleArc",6},
        {"gdi32","ArcTo",9},
        {"gdi32","PolyDraw",4},
        {"gdi32","CreateEllipticRgnIndirect",1},
        {"gdi32","TabbedTextOutA",8},
        {"gdi32","TabbedTextOutW",8},
        {"gdi32","GetTabbedTextExtentA",5},
        {"gdi32","GetTabbedTextExtentW",5},
        {"gdi32","PolyTextOutA",3},
        {"gdi32","PolyTextOutW",3},
        {"gdi32","CreateMetaFileA",1},
        {"gdi32","CreateMetaFileW",1},
        {"gdi32","CloseMetaFile",1},
        {"gdi32","DeleteMetaFile",1},
        {"gdi32","GetMetaFileA",1},
        {"gdi32","GetMetaFileW",1},
        {"gdi32","PlayMetaFile",2},
        {"gdi32","PlayMetaFileRecord",4},
        {"gdi32","PlayEnhMetaFileRecord",4},
        {"gdi32","GetEnhMetaFilePixelFormat",3},
        {"gdi32","EnumMetaFile",4},
        {"gdi32","GetMetaFileBitsEx",3},
        {"gdi32","SetMetaFileBitsEx",2},
        {"gdi32","CreateEnhMetaFileA",4},
        {"gdi32","CreateEnhMetaFileW",4},
        {"gdi32","CloseEnhMetaFile",1},
        {"gdi32","DeleteEnhMetaFile",1},
        {"gdi32","GetEnhMetaFileA",1},
        {"gdi32","GetEnhMetaFileW",1},
        {"gdi32","CopyEnhMetaFileA",2},
        {"gdi32","CopyEnhMetaFileW",2},
        {"gdi32","PlayEnhMetaFile",3},
        {"gdi32","EnumEnhMetaFile",5},
        {"gdi32","GetEnhMetaFileBits",3},
        {"gdi32","SetEnhMetaFileBits",2},
        {"gdi32","GetEnhMetaFileHeader",3},
        {"gdi32","GetEnhMetaFileDescriptionA",3},
        {"gdi32","GetEnhMetaFileDescriptionW",3},
        {"gdi32","GetEnhMetaFilePaletteEntries",3},
        {"gdi32","GetWinMetaFileBits",5},
        {"gdi32","SetWinMetaFileBits",4},
        {"gdi32","StartDocA",2},
        {"gdi32","StartDocW",2},
        {"gdi32","StartPage",1},
        {"gdi32","EndPage",1},
        {"gdi32","EndDoc",1},
        {"gdi32","AbortDoc",1},
        {"gdi32","SetAbortProc",2},
        {"gdi32","ResetDCA",2},
        {"gdi32","ResetDCW",2},
        {"gdi32","CreateColorSpaceA",1},
        {"gdi32","CreateColorSpaceW",1},
        {"gdi32","DeleteColorSpace",1},
        {"gdi32","SetColorSpace",2},
        {"gdi32","GetColorSpace",1},
        {"gdi32","GetLogColorSpaceA",3},
        {"gdi32","GetLogColorSpaceW",3},
        {"gdi32","CheckColorsInGamut",4},
        {"gdi32","EnumICMProfilesA",3},
        {"gdi32","EnumICMProfilesW",3},
        {"gdi32","UpdateICMRegKeyA",4},
        {"gdi32","UpdateICMRegKeyW",4},
        {"gdi32","SetICMProfileA",2},
        {"gdi32","SetICMProfileW",2},
        {"gdi32","ColorMatchToTarget",3},
        {"gdi32","TranslateBitmapBits",10},
        // gdiplus: the GDI+ 2D flat API renders on the DC surface
        {"gdiplus","GdiplusStartup",3},{"gdiplus","GdiplusShutdown",1},
        {"gdiplus","GdipAlloc",1},{"gdiplus","GdipFree",1},
        {"gdiplus","GdipCreateFromHDC",2},{"gdiplus","GdipCreateFromHDCEx",6},
        {"gdiplus","GdipCreateFromHWND",2},{"gdiplus","GdipDeleteGraphics",1},
        {"gdiplus","GdipGetDC",2},{"gdiplus","GdipReleaseDC",2},
        {"gdiplus","GdipGetDpiX",2},{"gdiplus","GdipGetDpiY",2},
        {"gdiplus","GdipTranslateTransform",4},
        {"gdiplus","GdipResetTransform",1},{"gdiplus","GdipResetClip",1},{"gdiplus","GdipScaleTransform",4},
        {"gdiplus","GdipRotateTransform",3},{"gdiplus","GdipSetPageUnit",2},
        // GDI+ matrices and the world transform
        {"gdiplus","GdipCreateMatrix",1},{"gdiplus","GdipCreateMatrix2",7},
        {"gdiplus","GdipCloneMatrix",2},{"gdiplus","GdipDeleteMatrix",1},
        {"gdiplus","GdipSetMatrixElements",7},{"gdiplus","GdipGetMatrixElements",2},
        {"gdiplus","GdipMultiplyMatrix",3},{"gdiplus","GdipTranslateMatrix",4},
        {"gdiplus","GdipScaleMatrix",4},{"gdiplus","GdipRotateMatrix",3},
        {"gdiplus","GdipInvertMatrix",1},{"gdiplus","GdipTransformMatrixPoints",3},
        {"gdiplus","GdipSetWorldTransform",2},{"gdiplus","GdipGetWorldTransform",2},
        {"gdiplus","GdipGetMatrixLastStatus",1},{"gdiplus","GdipTransformPoints",5},
        {"gdiplus","GdipSetSmoothingMode",2},
        {"gdiplus","GdipSetInterpolationMode",2},
        {"gdiplus","GdipSetPixelOffsetMode",2},
        {"gdiplus","GdipSetCompositingMode",2},
        {"gdiplus","GdipSetCompositingQuality",2},
        {"gdiplus","GdipSetTextRenderingHint",2},
        {"gdiplus","GdipCreateSolidFill",2},
        {"gdiplus","GdipSetSolidFillColor",2},
        {"gdiplus","GdipGetSolidFillColor",2},{"gdiplus","GdipDeleteBrush",1},
        {"gdiplus","GdipCloneBrush",2},{"gdiplus","GdipCreatePen1",4},
        {"gdiplus","GdipCreatePen2",4},{"gdiplus","GdipDeletePen",1},
        {"gdiplus","GdipSetPenColor",2},{"gdiplus","GdipSetPenWidth",2},
        {"gdiplus","GdipSetPenEndCap",2},{"gdiplus","GdipSetPenStartCap",2},
        {"gdiplus","GdipSetPenLineJoin",2},
        {"gdiplus","GdipSetPenDashStyle",2},
        {"gdiplus","GdipSetPenLineCap197819",4},
        {"gdiplus","GdipFillRectangleI",6},{"gdiplus","GdipFillRectangle",6},
        {"gdiplus","GdipFillRectanglesI",4},
        {"gdiplus","GdipDrawRectangleI",6},{"gdiplus","GdipDrawRectangle",6},
        {"gdiplus","GdipDrawLineI",6},{"gdiplus","GdipDrawLine",6},
        {"gdiplus","GdipDrawLinesI",4},{"gdiplus","GdipDrawLines",4},
        {"gdiplus","GdipFillEllipseI",6},{"gdiplus","GdipFillEllipse",6},
        {"gdiplus","GdipDrawEllipseI",6},{"gdiplus","GdipDrawEllipse",6},
        {"gdiplus","GdipFillPolygonI",5},{"gdiplus","GdipDrawPolygonI",4},
        {"gdiplus","GdipDrawArcI",8},{"gdiplus","GdipDrawPieI",8},
        {"gdiplus","GdipCreatePath",2},{"gdiplus","GdipDeletePath",1},
        {"gdiplus","GdipResetPath",1},{"gdiplus","GdipAddPathRectangle",5},
        {"gdiplus","GdipAddPathEllipse",5},{"gdiplus","GdipAddPathLine",5},
        {"gdiplus","GdipAddPathLine2",3},{"gdiplus","GdipAddPathLines",3},
        {"gdiplus","GdipAddPathArc",7},{"gdiplus","GdipAddPathPolygon",3},
        {"gdiplus","GdipAddPathPolygonI",3},{"gdiplus","GdipStartFigure",1},
        {"gdiplus","GdipClosePathFigure",1},
        {"gdiplus","GdipClosePathFigures",1},{"gdiplus","GdipFillPath",3},
        {"gdiplus","GdipDrawPath",3},
        {"gdiplus","GdipCreateBitmapFromScan0",6},
        {"gdiplus","GdipCloneImage",2},{"gdiplus","GdipDisposeImage",1},
        {"gdiplus","GdipGetImageWidth",2},{"gdiplus","GdipGetImageHeight",2},
        {"gdiplus","GdipBitmapGetPixel",4},{"gdiplus","GdipBitmapSetPixel",4},
        {"gdiplus","GdipBitmapLockBits",5},
        {"gdiplus","GdipBitmapUnlockBits",2},{"gdiplus","GdipDrawImageI",4},
        {"gdiplus","GdipDrawImage",4},{"gdiplus","GdipDrawImageRectI",6},
        {"gdiplus","GdipDrawImageRect",6},
        {"gdiplus","GdipDrawImageRectRectI",14},
        {"gdiplus","GdipDrawImageRectRect",14},
        {"gdiplus","GdipCreateImageAttributes",1},
        {"gdiplus","GdipDisposeImageAttributes",1},
        {"gdiplus","GdipSetImageAttributesWrapMode",4},
        {"gdiplus","GdipSetImageAttributesColorMatrix",6},
        {"gdiplus","GdipCreateFontFamilyFromName",3},
        {"gdiplus","GdipDeleteFontFamily",1},{"gdiplus","GdipCreateFont",5},
        {"gdiplus","GdipDeleteFont",1},{"gdiplus","GdipGetFontSize",2},
        {"gdiplus","GdipCreateStringFormat",3},
        {"gdiplus","GdipDeleteStringFormat",1},
        {"gdiplus","GdipSetStringFormatAlign",2},
        {"gdiplus","GdipDrawString",7},{"gdiplus","GdipMeasureString",9},
        // msimg32: blended / transparent / gradient composites
        {"msimg32","AlphaBlend",11},{"msimg32","TransparentBlt",11},
        {"msimg32","GradientFill",6},
        // advapi32
        {"advapi32","RegOpenKeyExA",5},{"advapi32","RegOpenKeyExW",5},
        {"advapi32","RegQueryValueExA",6},{"advapi32","RegQueryValueExW",6},
        {"advapi32","RegSetValueExA",6},{"advapi32","RegSetValueExW",6},
        {"advapi32","RegCloseKey",1},{"advapi32","RegCreateKeyExA",9},
        {"advapi32","RegCreateKeyExW",9},{"advapi32","RegEnumKeyExA",8},
        {"advapi32","RegEnumValueA",8},{"advapi32","RegDeleteKeyA",2},
        {"advapi32","OpenProcessToken",3},{"advapi32","GetTokenInformation",5},
        {"advapi32","GetKernelObjectSecurity",5},
        {"advapi32","SetKernelObjectSecurity",3},
        {"advapi32","ImpersonateNamedPipeClient",1},
        // ole32 / oleaut32
        {"ole32","CoInitialize",1},{"ole32","CoInitializeEx",2},
        {"ole32","CoUninitialize",0},{"ole32","CoCreateInstance",5},
        {"ole32","CoTaskMemAlloc",1},{"ole32","CoTaskMemFree",1},
        {"ole32","CoGetMalloc",2},{"ole32","CreateAsyncBindCtx",4},
        {"crypt32","CryptDecodeObjectEx",8},{"crypt32","CryptDecodeObject",7},
        {"crypt32","PFXImportCertStore",3},{"crypt32","PFXIsPFXBlob",1},
        {"crypt32","PFXVerifyPassword",3},
        {"oleaut32","SysAllocString",1},{"oleaut32","SysFreeString",1},
        {"oleaut32","SysStringLen",1},{"oleaut32","VariantInit",1},
        {"oleaut32","VariantClear",1},{"oleaut32","#148",3},
        {"oleaut32","SafeArrayPtrOfIndex",3},
        // shell32 / shlwapi / comctl32
        {"shell32","SHGetFolderPathA",5},{"shell32","SHGetFolderPathW",5},
        {"shell32","SHGetKnownFolderPath",4},{"shell32","ShellExecuteA",6},
        {"shell32","ShellExecuteW",6},{"shell32","SHGetFileInfoA",5},
        {"shlwapi","PathFileExistsA",1},{"shlwapi","PathFileExistsW",1},
        {"shlwapi","PathCombineA",3},{"shlwapi","PathRemoveFileSpecA",1},
        {"comctl32","InitCommonControls",0},{"comctl32","InitCommonControlsEx",1},
        // winmm / ws2_32
        {"winmm","timeBeginPeriod",1},{"winmm","timeEndPeriod",1},
        {"winmm","timeGetTime",0},{"winmm","PlaySoundA",3},
        {"winmm","PlaySoundW",3},{"winmm","mciSendStringA",4},
        {"ws2_32","WSAStartup",2},{"ws2_32","WSACleanup",0},
        {"ws2_32","socket",3},{"ws2_32","closesocket",1},
        {"ws2_32","connect",3},{"ws2_32","send",4},{"ws2_32","recv",4},
        {"ws2_32","bind",3},{"ws2_32","listen",2},{"ws2_32","accept",3},
        {"ws2_32","inet_addr",1},{"ws2_32","htons",1},{"ws2_32","ntohs",1},
        {"ws2_32","select",5},{"ws2_32","ioctlsocket",3},
        // crypt32 / psapi / version
        {"crypt32","CryptAcquireContextA",5},{"crypt32","CryptReleaseContext",2},
        {"crypt32","CryptGenRandom",3},
        {"psapi","EnumProcesses",3},{"psapi","GetProcessMemoryInfo",3},
        {"psapi","GetPerformanceInfo",2},{"psapi","QueryWorkingSetEx",3},
        {"psapi","K32QueryWorkingSetEx",3},
        {"psapi","GetModuleBaseNameA",4},{"psapi","GetModuleBaseNameW",4},
        {"psapi","GetModuleInformation",4},{"psapi","K32GetModuleInformation",4},
        {"dbghelp","SymGetSearchPathW",3},{"dbghelp","SymGetSearchPathA",3},
        {"dbghelp","SymSetSearchPathW",2},{"dbghelp","SymSetSearchPathA",2},
        {"version","GetFileVersionInfoSizeA",2},{"version","GetFileVersionInfoSizeW",2},
        {"version","GetFileVersionInfoSizeExA",3},{"version","GetFileVersionInfoSizeExW",3},
        {"version","GetFileVersionInfoA",4},{"version","GetFileVersionInfoW",4},
        {"version","GetFileVersionInfoExA",5},{"version","GetFileVersionInfoExW",5},
        {"version","VerQueryValueA",4},{"version","VerQueryValueW",4},
        {"version","VerLanguageNameA",3},{"version","VerLanguageNameW",3},
        // activation contexts (kernelbase forwards to kernel32)
        {"kernel32","CreateActCtxA",1},{"kernel32","CreateActCtxW",1},
        {"kernel32","AddRefActCtx",1},{"kernel32","ReleaseActCtx",1},
        {"kernel32","ActivateActCtx",2},{"kernel32","DeactivateActCtx",2},
        {"kernel32","GetCurrentActCtx",1},{"kernel32","ZombifyActCtx",1},
        {"kernel32","QueryActCtxW",7},{"kernel32","QueryActCtxSettingsW",7},
        {"kernel32","FindActCtxSectionStringA",5},{"kernel32","FindActCtxSectionStringW",5},
        {"kernel32","FindActCtxSectionGuid",5},
        // msvcrt / ucrtbase
        {"msvcrt","printf",1},{"msvcrt","sprintf",2},{"msvcrt","snprintf",3},
        {"msvcrt","wprintf",1},{"msvcrt","swprintf",3},{"msvcrt","vsnprintf",4},{"msvcrt","vswprintf",4},
        {"msvcrt","malloc",1},{"msvcrt","calloc",2},{"msvcrt","realloc",2},
        {"msvcrt","free",1},{"msvcrt","memcpy",3},{"msvcrt","memset",3},
        {"msvcrt","memmove",3},{"msvcrt","memcmp",3},{"msvcrt","strlen",1},
        {"msvcrt","strcmp",2},{"msvcrt","strcpy",2},{"msvcrt","strcat",2},
        {"msvcrt","fopen",2},{"msvcrt","fclose",1},{"msvcrt","fread",4},
        {"msvcrt","fwrite",4},{"msvcrt","fseek",3},{"msvcrt","ftell",1},
        {"msvcrt","exit",1},{"msvcrt","_exit",1},{"msvcrt","abort",0},
        {"msvcrt","_telli64",1},{"msvcrt","_ultoa",3},{"msvcrt","strspn",2},
        {"msvcrt","_EH_prolog",0},{"msvcrt","_except_handler3",4},
        {"msvcrt","__CxxFrameHandler3",4},
        {"msvcrt","_CxxThrowException",2},{"msvcr100","_CxxThrowException",2},
        // d3d / dxgi
        {"d3d9","Direct3DCreate9",1},{"d3d9","Direct3DCreate9Ex",2},
        {"d3d11","D3D11CreateDevice",10},{"d3d11","D3D11CreateDeviceAndSwapChain",12},
        {"d3d12","D3D12CreateDevice",4},{"dxgi","CreateDXGIFactory",2},
        {"dxgi","CreateDXGIFactory1",2},{"dxgi","CreateDXGIFactory2",3},
        {"d3dcompiler_47","D3DCompile",10},{"d3dcompiler_47","D3DCompileFromFile",7},
        // input / audio
        {"dinput8","DirectInput8Create",5},{"xinput1_3","XInputGetState",2},
        {"xinput1_4","XInputGetState",2},{"dsound","DirectSoundCreate",3},
        {"xinput1_1","XInputGetBaseBusInformation",2},{"xinput1_1","#108",2},
        {"xinput1_2","XInputGetBaseBusInformation",2},{"xinput1_2","#108",2},
        {"xinput1_3","XInputGetBaseBusInformation",2},{"xinput1_3","#108",2},
        {"xinput1_4","XInputGetBaseBusInformation",2},{"xinput1_4","#108",2},
        {"xinput9_1_0","XInputGetBaseBusInformation",2},{"xinput9_1_0","#108",2},
        {"xinputuap","XInputGetBaseBusInformation",2},{"xinputuap","#108",2},
        {"dsound","DirectSoundCreate8",3},{"xaudio2_9","XAudio2Create",3},
        {"opengl32","wglGetProcAddress",1},{"opengl32","wglCreateContext",1},
        {"opengl32","wglDeleteContext",1},{"opengl32","wglMakeCurrent",2},
        {"opengl32","wglSwapBuffers",1},
        {"opengl32","glFogiv",2},{"opengl32","glLightModeliv",2},
        {"opengl32","glLightiv",3},{"opengl32","glMaterialiv",3},
        {"opengl32","glTexGeniv",3},{"opengl32","glTexEnviv",3},
        {"opengl32","glGenQueriesARB",2},{"opengl32","glDeleteQueriesARB",2},
        {"opengl32","glBeginQueryARB",2},{"opengl32","glEndQueryARB",1},
        {"opengl32","glGetQueryObjectivARB",3},{"opengl32","glGetQueryObjectuivARB",3},
        {"opengl32","glGetQueryObjecti64v",3},{"opengl32","glGetQueryObjecti64vARB",3},
        {"opengl32","glGetQueryObjectui64v",3},{"opengl32","glGetQueryObjectui64vARB",3},
        {"opengl32","glGetQueryObjectui64vEXT",3},{"opengl32","glDeleteObjectARB",1},
        {"opengl32","glGetObjectParameterivARB",3},{"opengl32","glGetInfoLogARB",4},
        {"opengl32","glGetFramebufferAttachmentParameteriv",4},
        {"opengl32","glGetFramebufferAttachmentParameterivEXT",4},
        {"opengl32","glGetTexParameteriv",3},
        {"opengl32","glLightf",3},{"opengl32","glLightModelf",2},
        {"opengl32","glLightModeli",2},{"opengl32","glMaterialf",3},
        {"opengl32","glTexGeni",3},{"opengl32","glTexGenfv",3},
        {"opengl32","glTexEnvfv",3},{"opengl32","glColorMaterial",2},
        {"opengl32","glDebugMessageCallbackARB",2},
        // dstorage / dstoragecore
        {"dstorage","DStorageGetFactory",2},
        {"dstorage","DStorageSetConfiguration",1},
        {"dstorage","DStorageSetConfiguration1",1},
        {"dstorage","DStorageCreateCompressionCodec",4},
        // additional kernel32 / kernelbase PE32 coverage
        {"kernel32","GetOverlappedResult",4},{"kernel32","GetOverlappedResultEx",5},
        {"kernel32","CreateIoCompletionPort",4},{"kernel32","GetQueuedCompletionStatus",5},
        {"kernel32","GetQueuedCompletionStatusEx",6},{"kernel32","PostQueuedCompletionStatus",4},
        {"kernel32","CreateSemaphoreA",4},{"kernel32","CreateSemaphoreW",4},
        {"kernel32","OpenSemaphoreA",3},{"kernel32","OpenSemaphoreW",3},
        {"kernel32","OpenMutexA",3},{"kernel32","OpenMutexW",3},
        {"kernel32","OpenFileMappingW",3},{"kernel32","MapViewOfFileEx",6},
        {"kernel32","GetComputerNameA",2},{"kernel32","GetComputerNameW",2},
        {"kernel32","GetSystemDefaultLCID",0},{"kernel32","GetSystemDefaultLangID",0},
        {"kernel32","GetUserDefaultLCID",0},{"kernel32","GetUserDefaultLangID",0},
        {"kernel32","GetTempFileNameA",4},{"kernel32","GetTempFileNameW",4},
        {"kernel32","GetTempPath2W",2},{"kernel32","GetThreadId",1},
        {"kernel32","GetWindowsDirectoryW",2},
        {"kernel32","GetSystemWindowsDirectoryW",2},{"kernel32","PulseEvent",1},
        {"kernel32","QueueUserAPC",3},{"kernel32","QueueUserWorkItem",3},
        {"kernel32","RemoveDirectoryW",1},{"kernel32","SetThreadContext",2},
        {"kernel32","GetThreadContext",2},{"kernel32","CreateFiber",3},
        {"kernel32","CreateFiberEx",5},{"kernel32","DeleteFiber",1},
        {"kernel32","SwitchToFiber",1},{"kernel32","ConvertThreadToFiber",1},
        {"kernel32","ConvertThreadToFiberEx",2},{"kernel32","ConvertFiberToThread",0},
        {"kernel32","GetCurrentFiber",0},{"kernel32","GetFiberData",0},
        {"kernel32","CreateThreadpool",1},{"kernel32","CloseThreadpool",1},
        {"kernel32","CreateThreadpoolWork",3},{"kernel32","CloseThreadpoolWork",1},
        {"kernel32","CreateThreadpoolCleanupGroup",0},{"kernel32","CloseThreadpoolCleanupGroup",1},
        {"kernel32","RegisterWaitForSingleObject",6},{"kernel32","RegisterWaitForSingleObjectEx",5},
        {"kernel32","UnregisterWait",1},{"kernel32","UnregisterWaitEx",2},
        {"kernel32","InitializeThreadpoolEnvironment",1},{"kernel32","DestroyThreadpoolEnvironment",1},
        {"kernel32","LeaveCriticalSectionWhenCallbackReturns",2},
        {"kernel32","ReleaseMutexWhenCallbackReturns",2},
        {"kernel32","ReleaseSemaphoreWhenCallbackReturns",3},
        {"kernel32","SetEventWhenCallbackReturns",2},
        {"kernel32","ProcessIdToSessionId",2},
        {"kernel32","PowerCreateRequest",1},{"kernel32","PowerSetRequest",2},
        {"kernel32","PowerClearRequest",2},
        // additional ntdll coverage
        {"ntdll","NtAllocateVirtualMemory",6},{"ntdll","NtAllocateVirtualMemoryEx",7},
        {"ntdll","NtFreeVirtualMemory",4},{"ntdll","NtProtectVirtualMemory",5},
        {"ntdll","NtQueryVirtualMemory",6},{"ntdll","NtClose",1},
        {"ntdll","NtCreateEvent",5},{"ntdll","NtCreateFile",11},
        {"ntdll","NtReadFile",9},{"ntdll","NtWriteFile",9},
        {"ntdll","NtWaitForSingleObject",3},{"ntdll","NtSetEvent",2},
        {"ntdll","NtTerminateProcess",2},{"ntdll","ZwTerminateProcess",2},
        {"ntdll","NtQueryInformationFile",5},{"ntdll","NtQueryInformationProcess",5},
        {"ntdll","NtSetInformationThread",4},{"ntdll","ZwSetInformationThread",4},
        {"ntdll","NtQuerySystemInformation",4},{"ntdll","RtlGetVersion",1},
        {"ntdll","RtlVerifyVersionInfo",4},{"ntdll","RtlAddFunctionTable",3},
        {"ntdll","RtlDeleteFunctionTable",1},{"ntdll","RtlCaptureContext",1},
        {"ntdll","RtlLookupFunctionEntry",3},{"ntdll","RtlVirtualUnwind",8},
        {"ntdll","RtlPcToFileHeader",2},{"ntdll","RtlNtStatusToDosError",1},
        {"ntdll","RtlInitUnicodeString",2},{"ntdll","RtlInitAnsiString",2},
        {"ntdll","LdrGetProcedureAddress",4},
        {"ntdll","RtlFreeUnicodeString",1},{"ntdll","RtlFreeAnsiString",1},
        {"ntdll","RtlFreeOemString",1},{"ntdll","RtlAnsiStringToUnicodeString",3},
        {"ntdll","RtlUnicodeStringToAnsiString",3},{"ntdll","RtlCompareUnicodeString",3},
        {"ntdll","RtlEqualUnicodeString",3},{"ntdll","RtlUnwind",4},
        {"ntdll","RtlUnwindEx",6},{"ntdll","RtlExitUserProcess",1},
        {"ntdll","RtlGetLastWin32Error",0},{"ntdll","RtlSetLastWin32Error",1},
        {"ntdll","wine_get_version",0},
        // additional advapi32 + registry apiset coverage
        {"advapi32","RegOpenKeyA",3},{"advapi32","RegOpenKeyW",3},
        {"advapi32","RegCreateKeyA",3},{"advapi32","RegCreateKeyW",3},
        {"advapi32","RegDeleteKeyW",2},{"advapi32","RegDeleteKeyExA",4},
        {"advapi32","RegDeleteKeyExW",4},{"advapi32","RegDeleteTreeA",2},
        {"advapi32","RegDeleteTreeW",2},{"advapi32","RegDeleteValueA",2},
        {"advapi32","RegDeleteValueW",2},{"advapi32","RegEnumKeyA",4},
        {"advapi32","RegEnumKeyW",4},{"advapi32","RegEnumKeyExW",8},
        {"advapi32","RegEnumValueW",8},{"advapi32","RegFlushKey",1},
        {"advapi32","RegGetValueA",7},{"advapi32","RegGetValueW",7},
        {"advapi32","RegLoadKeyA",3},{"advapi32","RegLoadKeyW",3},
        {"advapi32","RegSaveKeyA",3},{"advapi32","RegSaveKeyW",3},
        {"advapi32","RegOpenCurrentUser",2},{"advapi32","RegQueryInfoKeyA",12},
        {"advapi32","RegQueryInfoKeyW",12},{"advapi32","RegConnectRegistryW",3},
        {"advapi32","RegDisablePredefinedCache",0},{"advapi32","RegQueryValueA",4},
        {"advapi32","RegQueryValueW",4},{"advapi32","RegSetValueA",5},
        {"advapi32","RegSetValueW",5},{"advapi32","RegSetKeyValueA",6},
        {"advapi32","RegSetKeyValueW",6},{"advapi32","RegDeleteKeyValueA",3},
        {"advapi32","RegDeleteKeyValueW",3},{"advapi32","RegNotifyChangeKeyValue",5},
        {"advapi32","RegOverridePredefKey",2},{"advapi32","GetUserNameA",2},
        {"advapi32","GetUserNameW",2},{"advapi32","CryptAcquireContextA",5},
        {"advapi32","CryptAcquireContextW",5},{"advapi32","CryptReleaseContext",2},
        {"advapi32","CryptGenRandom",3},{"advapi32","CryptCreateHash",5},
        {"advapi32","CryptHashData",4},{"advapi32","CryptGetHashParam",5},
        {"advapi32","CryptSetHashParam",4},{"advapi32","CryptDestroyHash",1},
        {"advapi32","CryptDestroyKey",1},{"advapi32","CryptDecrypt",6},
        {"advapi32","CryptImportKey",6},{"advapi32","CryptEncrypt",7},
        {"crypt32","CryptEncodeObject",5},
        {"advapi32","CryptExportKey",6},{"advapi32","CryptGetProvParam",5},
        {"advapi32","CryptGetUserKey",3},{"advapi32","CryptEnumProvidersW",6},
        {"advapi32","CryptSignHashW",6},{"advapi32","CryptVerifySignatureA",6},
        {"advapi32","CryptVerifySignatureW",6},{"advapi32","SystemFunction036",2},
        {"advapi32","AllocateAndInitializeSid",11},{"advapi32","FreeSid",1},
        {"advapi32","EqualSid",2},{"advapi32","IsValidSid",1},
        {"advapi32","GetLengthSid",1},{"advapi32","GetSidSubAuthority",2},
        {"advapi32","GetSidSubAuthorityCount",1},{"advapi32","ConvertSidToStringSidW",2},
        {"advapi32","ConvertStringSecurityDescriptorToSecurityDescriptorW",4},
        {"advapi32","InitializeSecurityDescriptor",2},{"advapi32","SetSecurityDescriptorDacl",4},
        {"advapi32","CheckTokenMembership",3},{"advapi32","LookupPrivilegeValueA",3},
        {"advapi32","LookupPrivilegeValueW",3},{"advapi32","AdjustTokenPrivileges",6},
        {"advapi32","LsaNtStatusToWinError",1},
        // additional gdi32 coverage
        {"gdi32","CombineRgn",4},{"gdi32","CreateBitmap",5},
        {"gdi32","CreateBrushIndirect",1},{"gdi32","CreateCompatibleBitmap",3},
        {"gdi32","CreateDCA",4},{"gdi32","CreateDCW",4},
        {"gdi32","CreateDIBPatternBrushPt",2},{"gdi32","CreateEllipticRgn",4},
        {"gdi32","CreatePatternBrush",1},{"gdi32","CreatePenIndirect",1},
        {"gdi32","CreatePolygonRgn",3},{"gdi32","CreateRectRgn",4},
        {"gdi32","CreateRectRgnIndirect",1},{"gdi32","DescribePixelFormat",4},
        {"gdi32","Ellipse",5},{"gdi32","ExtCreatePen",5},
        {"gdi32","ExtEscape",6},{"gdi32","ExtSelectClipRgn",3},
        {"gdi32","ExtTextOutW",8},{"gdi32","GdiFlush",0},
        {"gdi32","GetClipBox",2},{"gdi32","GetDC",1},
        {"gdi32","GetDIBits",7},{"gdi32","GetDeviceGammaRamp",2},
        {"gdi32","GetICMProfileW",3},{"gdi32","GetKerningPairsW",3},
        {"gdi32","GetMapMode",1},{"gdi32","GetObjectW",3},
        {"gdi32","GetPixelFormat",1},{"gdi32","GetRgnBox",2},
        {"gdi32","GetStretchBltMode",1},{"gdi32","GetTextExtentPoint32A",4},
        {"gdi32","GetTextExtentPoint32W",4},{"gdi32","GetTextMetricsA",2},
        {"gdi32","GetTextMetricsW",2},{"gdi32","LineTo",3},
        {"gdi32","MoveToEx",4},{"gdi32","OffsetRgn",3},
        {"gdi32","PatBlt",6},{"gdi32","Polygon",3},
        {"gdi32","Polyline",3},{"gdi32","PtInRegion",3},
        {"gdi32","RectInRegion",2},{"gdi32","ReleaseDC",2},
        {"gdi32","RemoveFontResourceExW",3},{"gdi32","RestoreDC",2},
        {"gdi32","RoundRect",7},{"gdi32","SaveDC",1},
        {"gdi32","SelectClipRgn",2},{"gdi32","SetDIBits",7},
        {"gdi32","SetDIBitsToDevice",12},{"gdi32","SetDeviceGammaRamp",2},
        {"gdi32","SetStretchBltMode",2},{"gdi32","SetViewportOrgEx",4},
        {"gdi32","SetWindowOrgEx",4},{"gdi32","StretchDIBits",13},
        // additional ws2_32 / wsock32 coverage
        {"ws2_32","WSAGetLastError",0},{"ws2_32","WSASetLastError",1},
        {"ws2_32","sendto",6},{"ws2_32","recvfrom",6},
        {"ws2_32","setsockopt",5},{"ws2_32","getsockopt",5},
        {"ws2_32","getpeername",3},{"ws2_32","getsockname",3},
        {"ws2_32","shutdown",2},{"ws2_32","gethostbyname",1},
        {"ws2_32","gethostbyaddr",3},{"ws2_32","gethostname",2},
        {"ws2_32","getaddrinfo",4},{"ws2_32","freeaddrinfo",1},
        {"ws2_32","getnameinfo",7},{"ws2_32","inet_ntoa",1},
        {"ws2_32","htonl",1},{"ws2_32","ntohl",1},
        {"ws2_32","WSAIoctl",9},{"ws2_32","WSAPoll",3},
        {"ws2_32","WSAAsyncSelect",4},{"ws2_32","__WSAFDIsSet",2},
        // steam
        {"steam_api","SteamAPI_Init",0},{"steam_api","SteamAPI_InitEx",1},
        {"steam_api","SteamAPI_InitFlat",1},{"steam_api","SteamAPI_InitSafe",0},
        {"steam_api","SteamAPI_Shutdown",0},
        {"steam_api","SteamAPI_IsSteamRunning",0},
        {"steam_api","SteamAPI_RestartAppIfNecessary",1},
        {"steam_api","SteamAPI_RunCallbacks",0},
        {"steam_api","SteamAPI_RegisterCallback",2},
        {"steam_api","SteamAPI_UnregisterCallback",1},
        {"steam_api","SteamAPI_RegisterCallResult",2},
        {"steam_api","SteamAPI_UnregisterCallResult",2},
        {"steam_api","SteamAPI_GetHSteamUser",0},
        {"steam_api","SteamAPI_GetHSteamPipe",0},
        {"steam_api","SteamAPI_ISteamUserStats_RequestCurrentStats",1},
        {"steam_api","SteamAPI_GetSteamInstallPath",0},
        {"steam_api","SteamAPI_SetBreakpadAppID",1},
        {"steam_api","SteamAPI_SetMiniDumpComment",1},
        {"steam_api","SteamAPI_SetTryCatchCallbacks",1},
        {"steam_api","SteamAPI_UseBreakpadCrashHandler",6},
        {"steam_api","SteamAPI_WriteMiniDump",3},
        {"steam_api","SteamInternal_CreateInterface",1},
        {"steam_api","SteamInternal_FindOrCreateUserInterface",2},
        {"steam_api","SteamInternal_FindOrCreateGameServerInterface",2},
        {"steam_api","SteamInternal_ContextInit",1},
        {"steam_api","SteamInternal_SteamAPI_Init",2},
        {"steam_api","SteamClient",0},{"steam_api","SteamUser",0},
        {"steam_api","SteamApps",0},{"steam_api","SteamUtils",0},
        {"steam_api","SteamUserStats",0},{"steam_api","SteamRemoteStorage",0},
        {"steam_api","SteamFriends",0},{"steam_api","SteamScreenshots",0},
        {"steam_api","SteamMatchmaking",0},{"steam_api","SteamNetworking",0},
        {"steam_api","SteamHTTP",0},{"steam_api","SteamController",0},
        {"steam_api","SteamUGC",0},{"steam_api","SteamInput",0},
        {"steam_api","SteamGameServer_BSecure",0},
        {"steam_api","SteamGameServer_GetHSteamPipe",0},
        {"steam_api","SteamGameServer_GetHSteamUser",0},
        {"steam_api","SteamGameServer_GetSteamID",0},
        {"steam_api","SteamGameServer_InitSafe",0},
        {"steam_api","SteamGameServer_Init",0},
        {"steam_api","SteamGameServerClient",0},
        {"steam_api","SteamGameServerNetworking",0},
        {"steam_api","SteamGameServerUtils",0},
        {"steam_api","SteamGameServerHTTP",0},
        {"steam_api","SteamGameServerUGC",0},
        {"steam_api","SteamGameServerInventory",0},
        {"d3dx11_43","D3DX11CheckVersion",2},
        {"d3dx11_47","D3DX11CheckVersion",2},
        {"d3dx10_33","D3DX10CheckVersion",2},{"d3dx10_33","D3DX11CheckVersion",2},
        {"d3dx10_34","D3DX10CheckVersion",2},{"d3dx10_34","D3DX11CheckVersion",2},
        {"d3dx10_35","D3DX10CheckVersion",2},{"d3dx10_35","D3DX11CheckVersion",2},
        {"d3dx10_36","D3DX10CheckVersion",2},{"d3dx10_36","D3DX11CheckVersion",2},
        {"d3dx10_37","D3DX10CheckVersion",2},{"d3dx10_37","D3DX11CheckVersion",2},
        {"d3dx10_38","D3DX10CheckVersion",2},{"d3dx10_38","D3DX11CheckVersion",2},
        {"d3dx10_39","D3DX10CheckVersion",2},{"d3dx10_39","D3DX11CheckVersion",2},
        {"d3dx10_43","D3DX10CheckVersion",2},{"d3dx10_43","D3DX11CheckVersion",2},
        {"d3dx10_47","D3DX10CheckVersion",2},{"d3dx10_47","D3DX11CheckVersion",2},
        {"d3dx11_43","D3DX10CheckVersion",2},{"d3dx11_47","D3DX10CheckVersion",2},
        {"wininet","InternetSetStatusCallbackA",2},
        {"wininet","InternetSetStatusCallbackW",2},
        {"kernel32","IsBadReadPtr",2},{"kernel32","IsBadWritePtr",2},
        {"kernel32","IsBadCodePtr",1},{"kernel32","IsDBCSLeadByte",1},
        {"kernel32","IsBadStringPtrA",2},{"kernel32","IsBadStringPtrW",2},
        {"advapi32","TraceMessage",4},
        {"steam_api","g_pSteamClientGameServer",0},
        {"steam_api","_g_pSteamClientGameServer",0},
        {"steam_api","SteamGameServer_RunCallbacks",0},
        {"steam_api","SteamGameServer_Shutdown",0},
        {"steam_api","Steam_GetHSteamUserCurrent",0},
        {"steam_api","Steam_RegisterInterfaceFuncs",2},
        {"steam_api","Steam_RunCallbacks",0},
        {"steam_api64","SteamAPI_Init",0},{"steam_api64","SteamAPI_InitEx",1},
        {"steam_api64","SteamAPI_InitFlat",1},{"steam_api64","SteamAPI_InitSafe",0},
        {"steam_api64","SteamAPI_Shutdown",0},
        {"steam_api64","SteamAPI_IsSteamRunning",0},
        {"steam_api64","SteamAPI_RestartAppIfNecessary",1},
        {"steam_api64","SteamAPI_RunCallbacks",0},
        {"steam_api64","SteamAPI_RegisterCallback",2},
        {"steam_api64","SteamAPI_UnregisterCallback",1},
        {"steam_api64","SteamAPI_RegisterCallResult",2},
        {"steam_api64","SteamAPI_UnregisterCallResult",2},
        {"steam_api64","SteamAPI_GetHSteamUser",0},
        {"steam_api64","SteamAPI_GetHSteamPipe",0},
        {"steam_api64","SteamAPI_ISteamUserStats_RequestCurrentStats",1},
        {"steam_api64","SteamAPI_GetSteamInstallPath",0},
        {"steam_api64","SteamAPI_SetBreakpadAppID",1},
        {"steam_api64","SteamAPI_SetMiniDumpComment",1},
        {"steam_api64","SteamAPI_SetTryCatchCallbacks",1},
        {"steam_api64","SteamAPI_UseBreakpadCrashHandler",6},
        {"steam_api64","SteamAPI_WriteMiniDump",3},
        {"steam_api64","SteamInternal_CreateInterface",1},
        {"steam_api64","SteamInternal_FindOrCreateUserInterface",2},
        {"steam_api64","SteamInternal_FindOrCreateGameServerInterface",2},
        {"steam_api64","SteamInternal_ContextInit",1},
        {"steam_api64","SteamInternal_SteamAPI_Init",2},
        {"steam_api64","SteamClient",0},{"steam_api64","SteamUser",0},
        {"steam_api64","SteamApps",0},{"steam_api64","SteamUtils",0},
        {"steam_api64","SteamUserStats",0},{"steam_api64","SteamRemoteStorage",0},
        {"steam_api64","SteamFriends",0},{"steam_api64","SteamScreenshots",0},
        {"steam_api64","SteamMatchmaking",0},{"steam_api64","SteamNetworking",0},
        {"steam_api64","SteamHTTP",0},{"steam_api64","SteamController",0},
        {"steam_api64","SteamUGC",0},{"steam_api64","SteamInput",0},
        {"steam_api64","SteamGameServer_BSecure",0},
        {"steam_api64","SteamGameServer_GetHSteamPipe",0},
        {"steam_api64","SteamGameServer_GetHSteamUser",0},
        {"steam_api64","SteamGameServer_GetSteamID",0},
        {"steam_api64","SteamGameServer_InitSafe",0},
        {"steam_api64","SteamGameServer_Init",0},
        {"steam_api64","SteamGameServerClient",0},
        {"steam_api64","g_pSteamClientGameServer",0},
        {"steam_api64","_g_pSteamClientGameServer",0},
        {"steam_api64","SteamGameServer_RunCallbacks",0},
        {"steam_api64","SteamGameServer_Shutdown",0},
        {"steam_api64","Steam_GetHSteamUserCurrent",0},
        {"steam_api64","Steam_RegisterInterfaceFuncs",2},
        {"steam_api64","Steam_RunCallbacks",0},
        {"ws2_32","WSAIoctl",9},
        {"ws2_32","getnameinfo",7},
        {"ws2_32","freeaddrinfo",1},
        {"ws2_32","getaddrinfo",4},
        {"winmm","midiOutShortMsg",2},
        {"winmm","midiInGetID",2},
        {"winmm","midiInPrepareHeader",3},
        {"winmm","midiInUnprepareHeader",3},
        {"winmm","midiInAddBuffer",3},
        {"kernel32","EnumResourceTypesW",3},
        {"kernel32","EnumResourceTypesA",3},
        {"comctl32","ImageList_Read",1},
        {"comctl32","ImageList_Write",2},
        {"cfgmgr32","CM_Open_DevNode_Key",6},
        {"setupapi","CM_Open_DevNode_Key",6},
        {"dnsapi","DnsQueryEx",3},
        {"pdh","PdhGetFormattedCounterArrayW",5},
        {"pdh","PdhGetFormattedCounterArrayA",5},
        {"winmm","timeKillEvent",1},
        {"winmm","midiOutGetNumDevs",0},
        {"winmm","midiOutGetDevCapsW",3},
        {"winmm","midiOutGetDevCapsA",3},
        {"winmm","midiOutGetErrorTextA",3},{"winmm","midiOutGetErrorTextW",3},
        {"winmm","midiOutGetVolume",2},
        {"winmm","midiOutSetVolume",2},
        {"winmm","midiOutOpen",5},
        {"winmm","midiStreamOpen",6},{"winmm","midiStreamClose",1},
        {"winmm","midiStreamOut",3},{"winmm","midiStreamProperty",3},
        {"winmm","midiStreamRestart",1},{"winmm","midiStreamStop",1},
        {"winmm","midiStreamPause",1},
        {"winmm","waveOutReset",1},
        {"winmm","waveOutWrite",3},
        {"winmm","waveOutUnprepareHeader",3},
        {"winmm","waveOutPrepareHeader",3},
        {"winmm","waveOutClose",1},
        {"winmm","waveOutOpen",6},
        {"winmm","timeGetDevCaps",2},
        {"winmm","midiOutReset",1},
        {"winmm","midiOutLongMsg",3},
        {"winmm","midiOutClose",1},
        {"winmm","midiOutUnprepareHeader",3},
        {"winmm","midiOutPrepareHeader",3},
        {"winmm","timeSetEvent",5},
        // winmm capture/output surface: waveIn and waveOut are REAL devices now,
        // so a PE32 caller needs the true arity. A guessed count pops the wrong
        // number of stack slots and corrupts the return address.
        {"winmm","waveInGetNumDevs",0},{"winmm","waveInGetDevCapsW",3},
        {"winmm","waveInGetDevCapsA",3},{"winmm","waveInOpen",6},
        {"winmm","waveInClose",1},{"winmm","waveInPrepareHeader",3},
        {"winmm","waveInUnprepareHeader",3},{"winmm","waveInAddBuffer",3},
        {"winmm","waveInStart",1},{"winmm","waveInStop",1},
        {"winmm","waveInReset",1},{"winmm","waveInMessage",4},
        {"winmm","waveInGetErrorTextW",3},{"winmm","waveInGetErrorTextA",3},
        {"winmm","waveOutGetNumDevs",0},{"winmm","waveOutGetDevCapsW",3},
        {"winmm","waveOutGetDevCapsA",3},{"winmm","waveOutGetPosition",3},
        {"winmm","waveOutSetVolume",2},{"winmm","waveOutGetVolume",2},
        {"winmm","waveOutPause",1},{"winmm","waveOutRestart",1},
        {"winmm","waveOutBreakLoop",1},{"winmm","waveOutMessage",4},
        {"winmm","waveOutGetErrorTextW",3},{"winmm","waveOutGetErrorTextA",3},
        {"winmm","mixerGetNumDevs",0},{"winmm","mixerOpen",5},
        {"winmm","mixerClose",1},{"winmm","mixerGetDevCapsA",3},
        {"winmm","mixerGetDevCapsW",3},{"winmm","mixerGetLineInfoA",3},
        {"winmm","mixerGetLineInfoW",3},{"winmm","mixerGetLineControlsA",3},
        {"winmm","mixerGetLineControlsW",3},
        {"winmm","mixerGetControlDetailsA",3},
        {"winmm","mixerGetControlDetailsW",3},
        {"winmm","mixerSetControlDetails",3},{"winmm","mixerMessage",4},
        {"winmm","waveOutGetID",2},
        {"winmm","joyGetNumDevs",0},{"winmm","joyGetPos",2},
        {"winmm","joyGetPosEx",2},{"winmm","joyGetDevCapsA",3},
        {"winmm","joyGetDevCapsW",3},{"winmm","joyGetThreshold",2},
        {"winmm","joySetThreshold",2},{"winmm","joySetCapture",4},
        {"winmm","joyReleaseCapture",1},{"winmm","joyConfigChanged",1},
        // msacm32 decodes for real now, so the 32-bit dispatcher must know
        // every one of its arities instead of guessing four arguments.
        {"msacm32","acmGetVersion",0},{"msacm32","acmStreamOpen",8},
        {"msacm32","acmStreamPrepareHeader",3},
        {"msacm32","acmStreamUnprepareHeader",3},
        {"msacm32","acmStreamConvert",3},{"msacm32","acmStreamSize",4},
        {"msacm32","acmStreamReset",2},{"msacm32","acmStreamClose",2},
        {"msacm32","acmFormatSuggest",5},{"msacm32","acmFormatTagEnumW",4},
        {"msacm32","acmFormatTagEnumA",4},{"msacm32","acmFormatEnumW",5},
        {"msacm32","acmFormatEnumA",5},{"msacm32","acmGetDriverHandle",2},
        {"msacm32","acmDriverEnum",3},{"msacm32","acmDriverID",3},
        {"imm32","ImmSetCompositionWindow",2},
        {"imm32","ImmNotifyIME",4},
        {"imm32","ImmGetCompositionStringW",4},
        {"imm32","ImmReleaseContext",2},
        {"imm32","ImmGetContext",1},
        {"imm32","ImmDisableTextFrameService",1},
        {"imm32","ImmGetProperty",2},
        {"imm32","ImmSetCandidateWindow",2},
        {"imm32","ImmSetCompositionFontA",2},{"imm32","ImmSetCompositionFontW",2},
        {"imm32","ImmGetCompositionFontA",2},{"imm32","ImmGetCompositionFontW",2},
        {"usp10","ScriptGetLogicalWidths",7},
        {"usp10","ScriptFreeCache",1},
        {"usp10","ScriptItemize",7},
        {"usp10","ScriptLayout",4},
        {"usp10","ScriptShape",10},
        {"usp10","ScriptPlace",9},
        {"usp10","ScriptBreak",4},
        {"winhttp","WinHttpOpen",5},
        {"winhttp","WinHttpCloseHandle",1},
        {"winhttp","WinHttpConnect",4},
        {"winhttp","WinHttpOpenRequest",7},
        {"winhttp","WinHttpSendRequest",7},
        {"winhttp","WinHttpReceiveResponse",2},
        {"winhttp","WinHttpQueryDataAvailable",2},
        {"winhttp","WinHttpReadData",4},
        {"winhttp","WinHttpQueryHeaders",6},
        {"winhttp","WinHttpCrackUrl",4},
        {"winhttp","WinHttpSetStatusCallback",4},
        {"winhttp","WinHttpSetTimeouts",5},
        {"bcrypt","BCryptGenRandom",4},
        {"kernel32","SetConsoleCtrlHandler",2},
        {"kernel32","GetModuleHandleExW",3},
        {"kernel32","FreeLibraryAndExitThread",2},
        {"kernel32","CreatePipe",4},
        {"kernel32","IsThreadAFiber",0},
        {"kernel32","GetDateFormatW",6},
        {"kernel32","GetTimeFormatW",6},
        {"kernel32","LCMapStringW",6},
        {"kernel32","GetConsoleOutputCP",0},
        {"kernel32","InterlockedFlushSList",1},
        {"kernel32","InterlockedPushEntrySList",2},
        {"kernel32","RtlUnwind",4},
        {"kernel32","GetStringTypeW",4},
        {"kernel32","CompareStringEx",9},
        {"kernel32","LCMapStringEx",9},
        {"kernel32","CloseThreadpoolWait",1},
        {"kernel32","SetThreadpoolWait",3},
        {"kernel32","CreateThreadpoolWait",3},
        {"kernel32","CloseThreadpoolTimer",1},
        {"kernel32","WaitForThreadpoolTimerCallbacks",2},
        {"kernel32","SetThreadpoolTimer",4},
        {"kernel32","CreateThreadpoolTimer",3},
        {"kernel32","FreeLibraryWhenCallbackReturns",2},
        {"kernel32","FormatMessageW",7},
        {"kernel32","FormatMessageA",7},
        {"kernel32","ExpandEnvironmentStringsW",3},
        {"kernel32","AddVectoredExceptionHandler",2},
        {"kernel32","AddVectoredContinueHandler",2},
        {"kernel32","RemoveVectoredContinueHandler",1},
        {"kernel32","RtlRestoreContext",2},
        {"ntdll","RtlRestoreContext",2},{"ntdll","NtContinue",2},
        {"ntdll","ZwContinue",2},{"ntdll","RtlRaiseException",1},
        {"kernel32","GetLocaleInfoEx",4},
        {"kernel32","GetCurrentDirectoryW",2},
        {"kernel32","GetUserDefaultLCID",0},
        {"kernel32","GetLogicalDriveStringsW",2},
        {"kernel32","SetErrorMode",1},
        {"kernel32","CompareStringW",6},
        {"kernel32","GetUserDefaultUILanguage",0},
        {"kernel32","AllocConsole",0},
        {"kernel32","FreeConsole",0},
        {"kernel32","GetConsoleScreenBufferInfo",2},
        {"kernel32","SetConsoleScreenBufferSize",2},
        {"kernel32","SignalObjectAndWait",4},
        {"kernel32","VerSetConditionMask",4},
        {"kernel32","VerifyVersionInfoW",4},
        {"kernel32","SetConsoleTitleW",1},
        {"kernel32","SetConsoleOutputCP",1},
        {"kernel32","ReleaseSemaphore",3},
        {"kernel32","CreateSemaphoreW",4},
        {"kernel32","CreateSemaphoreExW",6},
        {"kernel32","OpenThread",3},
        {"kernel32","GetProcessId",1},
        {"kernel32","GetThreadContext",2},
        {"kernel32","VirtualQueryEx",4},
        {"kernel32","SetNamedPipeHandleState",4},
        {"kernel32","TransactNamedPipe",7},
        {"kernel32","WaitNamedPipeW",2},
        {"kernel32","EnumSystemLocalesW",2},
        {"kernel32","FlushProcessWriteBuffers",0},
        {"kernel32","CreateEventExW",4},
        {"kernel32","InitOnceExecuteOnce",4},
        {"kernel32","CreateSymbolicLinkW",3},
        {"kernel32","CreateHardLinkW",3},
        {"kernel32","MoveFileExW",3},
        {"kernel32","CopyFileW",3},
        {"kernel32","CreateDirectoryExW",3},
        {"kernel32","DeviceIoControl",8},
        {"kernel32","AreFileApisANSI",0},
        {"kernel32","SetFileTime",4},
        {"kernel32","SetFileInformationByHandle",4},
        {"kernel32","SetFileAttributesW",2},
        {"kernel32","GetFinalPathNameByHandleW",4},
        {"kernel32","GetFileInformationByHandle",2},
        {"kernel32","GetFileAttributesExW",3},
        {"kernel32","FindFirstFileExW",6},
        {"kernel32","SetCurrentDirectoryW",1},
        {"kernel32","TryAcquireSRWLockShared",1},
        {"kernel32","AcquireSRWLockShared",1},
        {"kernel32","ReleaseSRWLockShared",1},
        {"kernel32","SleepConditionVariableSRW",4},
        {"kernel32","WakeAllConditionVariable",1},
        {"kernel32","WakeConditionVariable",1},
        {"kernel32","TryAcquireSRWLockExclusive",1},
        {"kernel32","AcquireSRWLockExclusive",1},
        {"kernel32","ReleaseSRWLockExclusive",1},
        {"kernel32","GetNativeSystemInfo",1},
        {"kernel32","SwitchToThread",0},
        {"kernel32","WaitForSingleObjectEx",3},
        {"kernel32","GetEnvironmentStringsW",0},
        {"kernel32","FreeEnvironmentStringsW",1},
        {"kernel32","IsValidLocale",2},
        {"shell32","SHGetDiskFreeSpaceExW",4},{"shell32","SHGetSettings",2},
        {"kernel32","GetDiskFreeSpaceExW",4},
        {"kernel32","GetDiskFreeSpaceExA",4},
        {"kernel32","GetDriveTypeA",1},
        {"kernel32","FindFirstFileExA",6},
        {"kernel32","VerifyVersionInfoA",4},
        {"kernel32","ExpandEnvironmentStringsA",3},
        {"kernel32","GetSystemTimeAdjustment",3},
        {"kernel32","SetSystemTime",1},
        {"kernel32","SetThreadExecutionState",1},
        {"kernel32","GetFileInformationByHandleExW",4},
        {"kernel32","SetFileInformationByHandleW",4},
        {"kernel32","GetStringTypeA",5},
        {"kernel32","LCMapStringA",6},
        {"kernel32","GetWindowsDirectoryW",2},
        {"advapi32","RegisterEventSourceA",2},
        {"advapi32","ReportEventA",9},
        {"advapi32","RegCreateKeyTransactedW",11},
        {"ws2_32","WSARecvFrom",9},
        {"user32","CharLowerBuffA",2},
        {"d3d9","D3DPERF_QueryRepeatFrame",0},
        {"d3d9","D3DPERF_SetOptions",1},
        {"d3d9core","D3DPERF_QueryRepeatFrame",0},
        {"d3d9core","D3DPERF_SetOptions",1},
        {"dwmapi","DwmGetColorizationColor",2},{"dwmapi","DwmEnableMMCSS",1},
        {"dstorage","DStorageGetFactory",2},
        {"dstorage","DStorageSetConfiguration",1},
        {"dstorage","DStorageSetConfiguration1",1},
        {"dstorage","DStorageCreateCompressionCodec",4},
        {"dstoragecore","DStorageGetFactory",2},
        {"dstoragecore","DStorageSetConfiguration",1},
        {"dstoragecore","DStorageSetConfiguration1",1},
        {"dstoragecore","DStorageCreateCompressionCodec",4},
        {"hid","HidP_SetUsageValueArray",9},
        {"hid","HidP_InitializeReportForID",5},
        // Timer queues + kernel32 gaps (Sekiro / Cuphead / Unity Mono)
        {"kernel32","CreateTimerQueue",0},
        {"kernel32","DeleteTimerQueue",1},
        {"kernel32","DeleteTimerQueueEx",2},
        {"kernel32","CreateTimerQueueTimer",7},
        {"kernel32","ChangeTimerQueueTimer",4},
        {"kernel32","DeleteTimerQueueTimer",3},
        {"kernel32","VerLanguageNameW",3},
        {"kernel32","VerLanguageNameA",3},
        {"kernel32","GetPriorityClass",1},
        {"kernel32","SetPriorityClass",2},
        {"kernel32","GetProcessWorkingSetSize",3},
        {"kernel32","SetProcessWorkingSetSize",3},
        {"kernel32","SetHandleCount",1},
        {"kernel32","OpenFile",3},
        {"kernel32","ReadDirectoryChangesW",8},
        {"kernel32","RtlInstallFunctionTableCallback",6},
        {"kernel32","FlushConsoleInputBuffer",1},
        {"kernel32","ReadConsoleInputA",4},
        {"kernel32","SetConsoleTextAttribute",2},
        // user32 gaps
        {"user32","FindWindowExW",4},
        {"user32","FindWindowExA",4},
        {"user32","SendInput",3},
        // R17 core slice
        {"user32","RealChildWindowFromPoint",3},
        {"user32","GetWindowRgnBox",2},
        {"user32","SetSysColors",3},
        {"user32","mouse_event",5},
        {"user32","SendMessageCallbackA",6},
        {"user32","SendMessageCallbackW",6},
        {"user32","CallMsgFilterA",2},
        {"user32","CallMsgFilterW",2},
        {"user32","BroadcastSystemMessageA",5},
        {"user32","BroadcastSystemMessageW",5},
        {"user32","BroadcastSystemMessageExA",6},
        {"user32","BroadcastSystemMessageExW",6},
        {"user32","ChangeWindowMessageFilterEx",4},
        {"user32","VkKeyScanExA",2},
        {"user32","VkKeyScanExW",2},
        {"user32","GetKeyboardType",1},
        {"user32","GetKBCodePage",0},
        {"user32","GetLastInputInfo",1},
        {"user32","CharNextExA",3},
        {"user32","CharNextExW",3},
        {"user32","CharPrevExA",4},
        {"user32","CharPrevExW",4},
        {"user32","IsCharAlphaA",1},
        {"user32","IsCharAlphaNumericA",1},
        {"user32","IsCharLowerA",1},
        {"user32","IsCharLowerW",1},
        {"user32","IsCharUpperA",1},
        {"user32","IsCharUpperW",1},
        {"user32","CharToOemA",2},
        {"user32","CharToOemW",2},
        {"user32","CharToOemBuffA",3},
        {"user32","CharToOemBuffW",3},
        {"user32","OemToCharW",2},
        {"user32","OemToCharBuffA",3},
        {"user32","OemToCharBuffW",3},
        {"user32","EnumPropsA",2},
        {"user32","EnumPropsW",2},
        {"user32","EnumPropsExA",3},
        {"user32","EnumPropsExW",3},
        {"user32","GetWindowContextHelpId",1},
        {"user32","SetWindowContextHelpId",2},
        {"user32","GetWindowWord",2},
        {"user32","SetWindowWord",3},
        {"user32","GetClassWord",2},
        {"user32","SetClassWord",3},
        {"user32","CloseWindow",1},
        {"user32","OpenIcon",1},
        {"user32","ShowOwnedPopups",2},
        {"user32","AnimateWindow",3},
        {"user32","CascadeWindows",5},
        {"user32","TileWindows",5},
        {"user32","ArrangeIconicWindows",1},
        {"user32","IsHungAppWindow",1},
        {"user32","IsGUIThread",1},
        {"user32","GetGUIThreadInfo",2},
        {"user32","GetComboBoxInfo",2},
        {"user32","GetListBoxInfo",1},
        {"user32","GetTitleBarInfo",2},
        {"user32","GetNextDlgGroupItem",3},
        {"user32","GetNextDlgTabItem",3},
        {"user32","RealGetWindowClassA",3},
        {"user32","RealGetWindowClassW",3},
        {"user32","BlockInput",1},
        {"user32","WinHelpA",4},
        {"user32","WinHelpW",4},
        {"user32","LockWorkStation",0},
        {"user32","RegisterShellHookWindow",1},
        {"user32","DeregisterShellHookWindow",1},
        {"user32","GetProgmanWindow",0},
        {"user32","GetTaskmanWindow",0},
        {"user32","MessageBoxTimeoutA",6},
        {"user32","MessageBoxTimeoutW",6},
        {"user32","CreateDesktopW",6},{"user32","CreateDesktopA",6},
        {"user32","CloseDesktop",1},{"user32","OpenInputDesktop",3},
        {"user32","CreateWindowStationW",4},
        {"user32","CreateWindowStationA",4},{"user32","CloseWindowStation",1},
        {"user32","keybd_event",4},
        {"user32","GetDlgItemInt",4},{"user32","SetDlgItemInt",4},
        {"user32","BeginDeferWindowPos",1},{"user32","DeferWindowPos",8},
        {"user32","EndDeferWindowPos",1},
        {"user32","CreateAcceleratorTableA",2},
        {"user32","CreateAcceleratorTableW",2},
        {"user32","DestroyAcceleratorTable",1},
        {"user32","TranslateAcceleratorA",3},
        {"user32","TranslateAcceleratorW",3},
        {"user32","ModifyMenuA",5},{"user32","ModifyMenuW",5},
        {"user32","WaitForInputIdle",2},
        {"user32","CopyImage",5},
        {"user32","DragDetect",3},
        {"user32","CreateDialogParamW",5},
        {"user32","CreateDialogParamA",5},
        {"user32","InsertMenuW",5},
        {"user32","GetMenuItemInfoW",4},
        {"user32","DeleteMenu",3},
        {"user32","GetClipboardFormatNameA",3},
        // run111 horizon-launcher os-fallback surface
        {"user32","GetClipboardFormatNameW",3},
        {"user32","RegisterSuspendResumeNotification",2},
        {"user32","UnregisterSuspendResumeNotification",1},
        {"advapi32","RegOpenKeyTransactedW",7},
        {"dwmapi","DwmGetCompositionTimingInfo",2},
        {"kernel32","GetBinaryTypeW",2},
        {"kernel32","GetPhysicallyInstalledSystemMemory",1},
        {"kernel32","GetUserPreferredUILanguages",4},
        {"ntdll","NtCancelIoFileEx",3},{"ntdll","ZwCancelIoFileEx",3},
        {"ntdll","NtDeviceIoControlFile",10},
        {"ntdll","ZwDeviceIoControlFile",10},
        {"ntdll","NtCreateNamedPipeFile",14},
        {"ntdll","ZwCreateNamedPipeFile",14},
        {"shell32","SHGetDesktopFolder",1},
        {"shell32","SHCreateItemFromIDList",3},
        {"shell32","SHCreateItemInKnownFolder",5},
        {"shell32","SHCreateItemFromRelativeName",5},
        {"shell32","SHCreateShellItem",5},
        {"shell32","SHGetIDListFromObject",2},
        {"shell32","SHParseDisplayName",5},
        {"shell32","SHGetNameFromIDList",3},
        {"shell32","SHBindToParent",4},
        {"shell32","ILAppendID",3},
        {"shell32","SHOpenFolderAndSelectItems",4},
        {"shfolder","SHGetDesktopFolder",1},
        {"shfolder","SHOpenFolderAndSelectItems",4},
        // run113 Portal/Source-tools os-fallback surface
        {"gdi32","GetBkColor",1},{"gdi32","GetTextColor",1},
        {"gdi32","SetROP2",2},{"gdi32","GetROP2",1},
        {"gdi32","GetLayout",1},{"gdi32","SetLayout",2},
        {"gdi32","GetViewportOrgEx",2},{"gdi32","GetWindowOrgEx",2},
        {"gdi32","OffsetViewportOrgEx",4},{"gdi32","OffsetWindowOrgEx",4},
        {"gdi32","GetViewportExtEx",2},{"gdi32","GetWindowExtEx",2},
        {"gdi32","SetViewportExtEx",4},{"gdi32","SetWindowExtEx",4},
        {"gdi32","ScaleViewportExtEx",6},{"gdi32","ScaleWindowExtEx",6},
        {"gdi32","DPtoLP",3},{"gdi32","LPtoDP",3},
        {"gdi32","PtVisible",3},{"gdi32","RectVisible",2},
        {"gdi32","SetRectRgn",5},{"gdi32","GetObjectType",1},
        {"gdi32","CreateHatchBrush",2},{"gdi32","CreateDIBitmap",6},
        {"gdi32","CopyMetaFileA",2},{"gdi32","CopyMetaFileW",2},
        {"gdi32","Escape",6},{"gdi32","GetSystemPaletteEntries",4},
        {"gdi32","GetNearestPaletteIndex",2},
        {"kernel32","GetFileAttributesExA",3},
        {"kernel32","GetVolumeInformationA",8},
        {"kernel32","GetProfileStringA",5},{"kernel32","GetProfileIntA",3},
        {"kernel32","WriteProfileStringA",3},
        {"kernel32","GlobalAddAtomA",1},{"kernel32","GlobalAddAtomW",1},
        {"kernel32","GlobalFindAtomA",1},{"kernel32","GlobalFindAtomW",1},
        {"kernel32","GlobalDeleteAtom",1},
        {"kernel32","GlobalDeleteAtomA",1},{"kernel32","GlobalDeleteAtomW",1},
        {"kernel32","ReadConsoleOutputCharacterA",5},
        {"kernel32","ReadConsoleOutputCharacterW",5},
        {"kernel32","ReadConsoleOutputAttribute",5},
        {"kernel32","WriteConsoleOutputCharacterA",5},
        {"kernel32","WriteConsoleOutputCharacterW",5},
        {"kernel32","WriteConsoleOutputAttributeA",5},
        {"kernel32","FillConsoleOutputCharacterA",5},
        {"kernel32","FillConsoleOutputCharacterW",5},
        {"kernel32","FillConsoleOutputAttribute",5},
        {"kernel32","ApiSetQueryApiSetPresence",2},
        {"kernel32","ApiSetQueryApiSetPresenceEx",3},
        {"kernelbase","ApiSetQueryApiSetPresence",2},
        {"kernelbase","ApiSetQueryApiSetPresenceEx",3},
        {"ntdll","ApiSetQueryApiSetPresence",2},
        {"ntdll","ApiSetQueryApiSetPresenceEx",3},
        {"user32","GetLastActivePopup",1},
        {"user32","SetDialogDpiChangeBehavior",3},
        {"user32","GetDialogDpiChangeBehavior",1},
        {"user32","SetProcessDefaultLayout",1},
        {"user32","GetProcessDefaultLayout",1},
        {"mf","MFInvokeCallback",2},
        {"opengl32","glUniform1ui",2},{"opengl32","glUniform2ui",3},
        {"opengl32","glUniform3ui",4},{"opengl32","glUniform4ui",5},
        {"opengl32","glUniform1uiv",3},{"opengl32","glUniform2uiv",3},
        {"opengl32","glUniform3uiv",3},{"opengl32","glUniform4uiv",3},
        {"opengl32","glUniform2iv",3},{"opengl32","glUniform3iv",3},
        {"opengl32","glUniform4iv",3},
        {"opengl32","glGetUniformiv",3},{"opengl32","glGetUniformfv",3},
        {"opengl32","glGetUniformuiv",3},
        {"opengl32","glTexParameterIiv",3},{"opengl32","glTexParameterIuiv",3},
        {"opengl32","glSamplerParameteriv",3},{"opengl32","glSamplerParameterfv",3},
        {"opengl32","glSamplerParameterIiv",3},{"opengl32","glSamplerParameterIuiv",3},
        {"opengl32","glGetSamplerParameteriv",3},{"opengl32","glGetSamplerParameterfv",3},
        {"opengl32","glGetSamplerParameterIiv",3},{"opengl32","glGetSamplerParameterIuiv",3},
        {"opengl32","glIsSampler",1},
        {"opengl32","glGetTexParameterIiv",3},
        {"opengl32","glGetTexParameterIuiv",3},
        {"kernel32","GlobalGetAtomNameA",3},
        {"kernel32","GlobalGetAtomNameW",3},
        {"kernel32","GlobalHandle",1},{"kernel32","GlobalFlags",1},
        {"kernel32","LoadStringA",4},
        {"user32","LoadStringA",4},{"user32","LoadStringW",4},
        {"user32","CharUpperBuffA",2},
        {"user32","CopyAcceleratorTableA",3},
        {"user32","CopyAcceleratorTableW",3},
        {"user32","CreateDialogIndirectParamA",5},
        {"user32","CreateDialogIndirectParamW",5},
        {"user32","DefFrameProcA",5},{"user32","DefFrameProcW",5},
        {"user32","DefMDIChildProcA",4},{"user32","DefMDIChildProcW",4},
        {"shell32","SHBrowseForFolderA",1},
        {"shfolder","SHBrowseForFolderA",1},
        {"shell32","SHGetPathFromIDListA",2},
        {"shell32","SHGetSpecialFolderLocation",3},
        {"shlwapi","PathFindExtensionA",1},
        {"shlwapi","PathStripToRootA",1},{"shlwapi","PathStripToRootW",1},
        {"oleaut32","VarBstrFromDate",5},{"oleaut32","#114",5},
        {"oleaut32","LoadTypeLib",2},{"oleaut32","#161",2},
        {"oleaut32","SystemTimeToVariantTime",2},{"oleaut32","#184",2},
        {"oleaut32","VariantTimeToSystemTime",3},{"oleaut32","#185",3},
        {"oleaut32","OleCreateFontIndirect",3},{"oleaut32","#420",3},
        {"oleaut32","DispGetIDsOfNames",4},{"oleaut32","DispInvoke",10},
        {"oleaut32","LoadTypeLibEx",3},{"oleaut32","LoadRegTypeLib",5},
        {"oleaut32","RegisterTypeLib",3},
        // advapi32 security/token/ACL gaps
        {"advapi32","OpenThreadToken",4},
        {"advapi32","DuplicateToken",3},
        {"advapi32","ImpersonateLoggedOnUser",1},
        {"advapi32","RevertToSelf",0},
        {"advapi32","LookupAccountSidW",7},
        {"advapi32","CopySid",3},
        {"advapi32","GetNamedSecurityInfoW",8},
        {"advapi32","SetNamedSecurityInfoW",7},
        {"advapi32","SetEntriesInAclW",4},
        {"advapi32","BuildTrusteeWithSidW",2},
        {"advapi32","GetEffectiveRightsFromAclW",3},
        {"advapi32","CreateProcessWithLogonW",11},
        // d3dcompiler fallbacks
        {"d3dcompiler_47","D3DCreateBlob",2},
        {"d3dcompiler_47","D3DGetBlobPart",5},
        {"d3dcompiler_47","D3DStripShader",4},
        // BotWRecomp / Unity IL2CPP / Cuphead discovered gaps
        {"kernel32","QueryFullProcessImageNameW",4},
        {"kernel32","QueryFullProcessImageNameA",4},
        {"ntdll","NtOpenFile",6},{"ntdll","ZwOpenFile",6},
        {"ntdll","NtQueryDirectoryFile",11},
        {"ntdll","ZwQueryDirectoryFile",11},
        {"ntdll","NtQueryDirectoryFileEx",10},
        {"ntdll","ZwQueryDirectoryFileEx",10},
        {"mfplat","MFCreateFile",5},
        {"mfplat","MFCreateMFByteStreamOnStream",2},  // run412
        {"mfplat","MFCreateSourceResolver",1},
        {"qwave","QOSCreateHandle",2},{"qwave","QOSAddSocketToFlow",6},
        {"qwave","QOSRemoveSocketFromFlow",4},{"qwave","QOSCloseHandle",1},
        {"qwave","QOSSetFlow",7},{"qwave","QOSQueryFlow",7},
        {"mf","MFCreateSourceResolver",1},
        {"evr","MFCreateSourceResolver",1},
        {"iphlpapi","GetIpAddrTable",3},
        {"shell32","ShellExecuteExA",1},
        {"shfolder","ShellExecuteExA",1},
        {"shfolder","ShellExecuteA",6},
        {"shfolder","ShellExecuteW",6},
        {"wsock32","#55",2},
        {"wsock32","#56",2},
        {"wsock32","getservbyname",2},
        {"wsock32","getservbyport",2},
        {"ws2_32","#55",2},
        {"ws2_32","#56",2},
        {"ws2_32","getservbyname",2},
        {"ws2_32","getservbyport",2},
        // kernel32 resource / date-time / user32 icon / dnsapi
        {"kernel32","FindResourceW",3},
        {"kernel32","FindResourceExW",4},
        {"kernel32","FindResourceA",3},
        {"kernel32","FindResourceExA",4},
        {"kernel32","SizeofResource",2},
        {"kernel32","LoadResource",2},
        {"kernel32","LockResource",1},
        {"kernel32","UnlockResource",1},
        {"kernel32","FreeResource",1},
        {"kernel32","EnumResourceNamesW",4},
        {"kernel32","LoadStringW",4},
        {"kernel32","GetDateFormatA",6},
        {"kernel32","GetTimeFormatA",6},
        {"user32","CreateIconFromResource",4},
        {"dnsapi","DnsFree",2},
        {"dnsapi","DnsRecordListFree",2},
        {"dnsapi","DnsQuery_A",6},
        {"dnsapi","DnsQuery_W",6},
        {"dnsapi","DnsQuery_UTF8",6},
        {"user32","IsClipboardFormatAvailable",1},
        {"user32","SetWindowPos",7},
        {"user32","EnumDisplayMonitors",4},
        {"user32","GetMonitorInfoW",2},
        {"user32","MonitorFromWindow",2},
        {"user32","EnumDisplaySettingsW",3},
        {"user32","ChangeDisplaySettingsW",2},
        {"user32","SetRectEmpty",1},
        {"user32","SetRect",5},
        {"user32","ClientToScreen",2},
        {"user32","ValidateRect",2},
        {"user32","GetUpdateRect",3},
        {"user32","GetWindowDC",1},
        {"user32","TrackMouseEvent",1},
        {"user32","GetKeyboardLayout",1},
        {"user32","GetClipboardData",1},
        {"user32","CloseClipboard",0},
        {"user32","OpenClipboard",1},
        {"user32","GetActiveWindow",0},
        {"user32","SendDlgItemMessageW",5},
        {"user32","SetDlgItemTextW",3},
        {"user32","GetDlgItem",2},
        {"user32","DialogBoxParamW",5},
        {"gdi32","SetDIBColorTable",4},
        {"gdi32","GetDIBColorTable",4},
        {"gdi32","CreateDIBSection",6},
        {"gdi32","SetPixelFormat",3},
        {"gdi32","SelectPalette",3},
        {"gdi32","GetPaletteEntries",4},
        {"gdi32","SetPaletteEntries",4},
        {"gdi32","SetMapMode",2},
        {"gdi32","AddFontResourceExW",3},
        {"gdi32","AddFontResourceW",1},{"gdi32","RemoveFontResourceW",1},
        {"gdi32","AddFontResourceA",1},{"gdi32","RemoveFontResourceA",1},
        {"gdi32","SwapBuffers",1},
        {"gdi32","GetOutlineTextMetricsW",3},
        {"gdi32","GetGlyphOutlineW",7},
        {"gdi32","GetGlyphOutlineA",7},
        {"gdi32","GetCharacterPlacementW",6},
        {"gdi32","GetCharacterPlacementA",6},
        {"gdi32","GetFontLanguageInfo",1},{"gdi32","GetFontResourceInfoW",4},
        {"gdi32","EnumFontFamiliesExW",5},
        {"gdi32","CreateFontIndirectW",1},
        {"gdi32","GetGlyphIndicesW",5},
        {"gdi32","CreatePalette",1},
        {"gdi32","RealizePalette",1},
        {"gdi32","ChoosePixelFormat",2},
        // kernel32 / kernelbase remaining threadpool, VirtualAlloc2, WER
        {"kernel32","CallbackMayRunLong",1},{"kernel32","CloseThreadpoolCleanupGroupMembers",3},
        {"kernel32","CreateFileMappingNumaW",7},{"kernel32","DisassociateCurrentThreadFromCallback",1},
        {"kernel32","IsThreadpoolTimerSet",1},{"kernel32","QueueUserAPC2",4},
        {"kernel32","SetThreadpoolCallbackCleanupGroup",3},{"kernel32","SetThreadpoolCallbackPool",2},
        {"kernel32","SetThreadpoolCallbackRunsLong",1},{"kernel32","SetThreadpoolThreadMaximum",2},
        {"kernel32","SetThreadpoolThreadMinimum",2},{"kernel32","SetThreadpoolTimerEx",4},
        {"kernel32","SetThreadpoolWaitEx",4},{"kernel32","SubmitThreadpoolWork",1},
        {"kernel32","TrySubmitThreadpoolCallback",3},{"kernel32","VirtualAlloc2",7},
        {"kernel32","VirtualAlloc2FromApp",7},{"kernel32","VirtualAllocEx",5},
        {"kernel32","VirtualFreeEx",4},{"kernel32","VirtualProtectEx",5},
        {"kernel32","WaitForMultipleObjectsEx",5},{"kernel32","WaitForThreadpoolWaitCallbacks",2},
        {"kernel32","WaitForThreadpoolWorkCallbacks",2},{"kernel32","WerGetFlags",2},
        {"kernel32","WerRegisterMemoryBlock",2},{"kernel32","WerRegisterRuntimeExceptionModule",2},
        {"kernel32","WerSetFlags",1},{"kernel32","WerUnregisterMemoryBlock",1},
        {"kernel32","WerUnregisterRuntimeExceptionModule",2},
        // advapi32 / sechost (SCM, ETW, LSA, SIDs)
        {"advapi32","CloseServiceHandle",1},{"advapi32","ControlService",3},
        {"advapi32","ConvertSidToStringSidW",2},{"advapi32","ConvertStringSidToSidA",2},
        {"advapi32","ConvertStringSidToSidW",2},{"advapi32","CreateServiceA",13},
        {"advapi32","CreateServiceW",13},{"advapi32","DeleteService",1},
        {"advapi32","EnumServicesStatusExA",10},{"advapi32","EnumServicesStatusExW",10},
        {"advapi32","EventEnabled",2},{"advapi32","EventProviderEnabled",3},
        {"advapi32","EventRegister",4},{"advapi32","EventSetInformation",4},
        {"advapi32","EventUnregister",1},{"advapi32","EventWrite",4},
        {"advapi32","EventWriteEx",8},{"advapi32","EventWriteString",4},
        {"advapi32","EventWriteTransfer",6},{"advapi32","LookupAccountNameA",7},
        {"advapi32","LookupAccountNameW",7},{"advapi32","LookupAccountSidA",7},
        {"advapi32","LookupAccountSidW",7},{"advapi32","LookupPrivilegeValueA",3},
        {"advapi32","LookupPrivilegeValueW",3},{"advapi32","LsaClose",1},
        {"advapi32","LsaFreeMemory",1},{"advapi32","LsaLookupNames2",6},
        {"advapi32","LsaLookupSids",5},{"advapi32","LsaLookupSids2",6},
        {"advapi32","LsaOpenPolicy",4},{"advapi32","LsaQueryInformationPolicy",3},
        {"advapi32","NotifyServiceStatusChangeA",3},{"advapi32","NotifyServiceStatusChangeW",3},
        {"advapi32","OpenSCManagerA",3},{"advapi32","OpenSCManagerW",3},
        {"advapi32","OpenServiceA",3},{"advapi32","OpenServiceW",3},
        {"advapi32","QueryServiceConfigA",4},{"advapi32","QueryServiceConfigW",4},
        {"advapi32","QueryServiceStatus",2},{"advapi32","QueryServiceStatusEx",5},
        {"advapi32","RegisterServiceCtrlHandlerA",2},{"advapi32","RegisterServiceCtrlHandlerW",2},
        {"advapi32","RegisterServiceCtrlHandlerExA",3},{"advapi32","RegisterServiceCtrlHandlerExW",3},
        {"advapi32","SetServiceStatus",2},{"advapi32","StartServiceA",3},
        {"advapi32","StartServiceW",3},{"advapi32","StartServiceCtrlDispatcherA",1},
        {"advapi32","StartServiceCtrlDispatcherW",1},
        // R14_ADVAPI_MARKER advapi32 depth (SCM/LSA/event-log/crypt/identity)
        {"advapi32","ControlServiceExA",4},{"advapi32","ControlServiceExW",4},
        {"advapi32","QueryServiceConfig2A",5},{"advapi32","QueryServiceConfig2W",5},
        {"advapi32","ChangeServiceConfigA",11},{"advapi32","ChangeServiceConfigW",11},
        {"advapi32","ChangeServiceConfig2A",3},{"advapi32","ChangeServiceConfig2W",3},
        {"advapi32","EnumServicesStatusA",8},{"advapi32","EnumServicesStatusW",8},
        {"advapi32","EnumDependentServicesA",7},{"advapi32","EnumDependentServicesW",7},
        {"advapi32","GetServiceDisplayNameA",4},{"advapi32","GetServiceDisplayNameW",4},
        {"advapi32","GetServiceKeyNameA",4},{"advapi32","GetServiceKeyNameW",4},
        {"advapi32","QueryServiceLockStatusA",4},{"advapi32","QueryServiceLockStatusW",4},
        {"advapi32","LockServiceDatabase",1},{"advapi32","UnlockServiceDatabase",1},
        {"advapi32","QueryServiceObjectSecurity",5},
        {"advapi32","SetServiceObjectSecurity",3},
        {"advapi32","LsaSetInformationPolicy",3},
        {"advapi32","LsaEnumerateLogonSessions",2},
        {"advapi32","LsaGetLogonSessionData",2},
        {"advapi32","OpenEventLogA",2},{"advapi32","OpenEventLogW",2},
        {"advapi32","CloseEventLog",1},
        {"advapi32","ReadEventLogA",7},{"advapi32","ReadEventLogW",7},
        {"advapi32","GetNumberOfEventLogRecords",2},
        {"advapi32","GetOldestEventLogRecord",2},
        {"advapi32","ClearEventLogA",2},{"advapi32","ClearEventLogW",2},
        {"advapi32","BackupEventLogA",2},{"advapi32","BackupEventLogW",2},
        {"advapi32","NotifyChangeEventLog",2},
        {"advapi32","CryptEnumProvidersA",6},
        {"advapi32","CryptEnumProviderTypesA",6},
        {"advapi32","CryptEnumProviderTypesW",6},
        {"advapi32","CryptSignHashA",6},
        // combase / api-ms-win-core-winrt-*
        {"combase","CoCreateFreeThreadedMarshaler",2},{"combase","CoCreateGuid",1},
        {"combase","CoCreateInstance",5},{"combase","CoCreateInstanceEx",6},
        {"combase","CoFreeUnusedLibraries",0},
        {"combase","CoGetInterfaceAndReleaseStream",3},
        {"combase","CoGetMarshalSizeMax",5},{"combase","CoMarshalInterface",6},
        {"combase","CoMarshalInterThreadInterfaceInStream",3},
        {"combase","CoQueryProxyBlanket",8},{"combase","CoRegisterClassObject",5},
        {"combase","CoReleaseMarshalData",1},{"combase","CoRevokeClassObject",1},
        {"combase","CoSetProxyBlanket",8},{"combase","CoUnmarshalInterface",3},
        {"combase","CoGetApartmentType",2},{"combase","CoGetClassObject",5},
        {"combase","CoInitialize",1},{"combase","CoInitializeEx",2},{"combase","CoIncrementMTAUsage",1},
        {"combase","CoDecrementMTAUsage",1},{"combase","CoTaskMemAlloc",1},
        {"combase","CoTaskMemFree",1},{"combase","CoTaskMemRealloc",2},
        {"combase","CoTaskMemSize",1},
        {"combase","CoUninitialize",0},{"combase","GetRestrictedErrorInfo",1},
        {"combase","PropVariantClear",1},{"combase","RoActivateInstance",2},
        {"combase","RoGetActivationFactory",3},{"combase","RoGetAgileReference",4},
        {"combase","RoGetBufferMarshaler",1},{"combase","RoInitialize",1},
        {"combase","RoOriginateError",2},{"combase","RoOriginateErrorW",3},
        {"combase","RoSetErrorReportingFlags",1},{"combase","RoTransformError",3},
        {"combase","RoUninitialize",0},{"combase","SetRestrictedErrorInfo",1},
        {"combase","StringFromGUID2",3},{"combase","WindowsCompareStringOrdinal",3},
        {"combase","WindowsConcatString",3},{"combase","WindowsCreateString",3},
        {"combase","WindowsCreateStringReference",4},{"combase","WindowsDeleteString",1},
        {"combase","WindowsDuplicateString",2},{"combase","WindowsGetStringLen",1},
        {"combase","WindowsGetStringRawBuffer",2},{"combase","WindowsIsStringEmpty",1},
        // ole32
        {"ole32","CLSIDFromProgID",2},{"ole32","CLSIDFromString",2},
        {"ole32","CoCreateFreeThreadedMarshaler",2},{"ole32","CoCreateGuid",1},
        {"ole32","CoFreeUnusedLibraries",0},{"ole32","CoFreeUnusedLibrariesEx",2},
        {"ole32","CoGetApartmentType",2},{"ole32","CoGetClassObject",5},
        {"ole32","CoGetContextToken",1},{"ole32","CoGetCurrentProcess",0},
        {"ole32","CoGetInterfaceAndReleaseStream",3},{"ole32","CoGetObjectContext",2},
        {"ole32","CoCreateInstanceEx",6},{"ole32","CoDecrementMTAUsage",1},
        {"ole32","CoGetMarshalSizeMax",5},{"ole32","CoIncrementMTAUsage",1},
        {"ole32","CoInitializeSecurity",9},{"ole32","CoMarshalInterface",6},
        {"ole32","CoMarshalInterThreadInterfaceInStream",3},
        {"ole32","CoQueryProxyBlanket",8},{"ole32","CoReleaseMarshalData",1},
        {"ole32","CoUnmarshalInterface",3},
        {"ole32","CoRegisterInitializeSpy",2},{"ole32","CoRevokeInitializeSpy",2},
        {"ole32","CoSetProxyBlanket",8},{"ole32","CoTaskMemRealloc",2},
        {"ole32","CoTaskMemSize",1},{"ole32","CoWaitForMultipleHandles",5},
        {"ole32","CreateStreamOnHGlobal",3},{"ole32","GetErrorInfo",2},
        {"ole32","GetHGlobalFromStream",2},{"ole32","IIDFromString",2},
        {"ole32","OleFlushClipboard",0},{"ole32","OleGetClipboard",1},
        {"ole32","OleInitialize",1},{"ole32","OleSetClipboard",1},
        {"ole32","OleUninitialize",0},{"ole32","ProgIDFromCLSID",2},
        {"ole32","PropVariantClear",1},{"ole32","PropVariantCopy",2},
        {"ole32","PropVariantInit",1},{"ole32","RegisterDragDrop",2},
        {"ole32","ReleaseStgMedium",1},{"ole32","RevokeDragDrop",1},
        {"ole32","RoGetAgileReference",4},{"ole32","SetErrorInfo",2},
        {"ole32","StringFromCLSID",2},{"ole32","StringFromGUID2",3},
        // oleaut32 (named + ordinals)
        {"oleaut32","GetErrorInfo",2},{"oleaut32","SetErrorInfo",2},
        {"oleaut32","SafeArrayAccessData",2},{"oleaut32","SafeArrayCreateVector",3},
        {"oleaut32","SafeArrayDestroy",1},{"oleaut32","SafeArrayGetDim",1},
        {"oleaut32","SafeArrayGetElement",3},{"oleaut32","SafeArrayGetLBound",3},
        {"oleaut32","SafeArrayGetUBound",3},{"oleaut32","SafeArrayGetVartype",2},
        {"oleaut32","SafeArrayLock",1},{"oleaut32","SafeArrayPutElement",3},
        {"oleaut32","SafeArrayUnaccessData",1},{"oleaut32","SafeArrayUnlock",1},
        {"oleaut32","SysAllocStringByteLen",2},{"oleaut32","SysAllocStringLen",2},
        {"oleaut32","SysReAllocString",2},{"oleaut32","SysReAllocStringLen",3},
        {"oleaut32","SysStringByteLen",1},{"oleaut32","VariantCopy",2},
        {"oleaut32","VariantCopyInd",2},{"oleaut32","VariantChangeType",4},
        {"oleaut32","SafeArrayCreate",3},{"oleaut32","SafeArrayCopy",2},
        {"oleaut32","SafeArrayDestroyData",1},{"oleaut32","SafeArrayRedim",2},
        {"oleaut32","SafeArrayCopyData",2},
        {"oleaut32","#2",1},{"oleaut32","#3",2},{"oleaut32","#4",2},{"oleaut32","#5",3},
        {"oleaut32","#6",1},{"oleaut32","#7",1},{"oleaut32","#8",1},{"oleaut32","#9",1},
        {"oleaut32","#10",2},{"oleaut32","#12",4},{"oleaut32","#15",3},{"oleaut32","#16",1},
        {"oleaut32","#17",1},{"oleaut32","#19",3},{"oleaut32","#20",3},{"oleaut32","#21",1},
        {"oleaut32","#22",1},{"oleaut32","#23",2},{"oleaut32","#24",1},{"oleaut32","#25",3},
        {"oleaut32","#26",3},{"oleaut32","#77",2},{"oleaut32","#148",3},{"oleaut32","#149",1},
        {"oleaut32","#150",2},{"oleaut32","#200",2},{"oleaut32","#201",2},{"oleaut32","#411",3},
        {"oleaut32","#11",2},{"oleaut32","#27",2},{"oleaut32","#39",1},
        {"oleaut32","#40",2},{"oleaut32","#412",2},
        // R13 oleaut32 Var arithmetic + Var<X>From<Y> family (slots).
        {"oleaut32","VarI1FromUI1",2},{"oleaut32","VarI1FromI2",2},{"oleaut32","VarI1FromUI2",2},
        {"oleaut32","VarI1FromI4",2},{"oleaut32","VarI1FromUI4",2},{"oleaut32","VarI1FromI8",3},
        {"oleaut32","VarI1FromUI8",3},{"oleaut32","VarI1FromInt",2},{"oleaut32","VarI1FromUint",2},
        {"oleaut32","VarI1FromR4",2},{"oleaut32","VarI1FromR8",3},{"oleaut32","VarI1FromCy",3},
        {"oleaut32","VarI1FromDate",3},{"oleaut32","VarI1FromDec",2},{"oleaut32","VarI1FromBool",2},
        {"oleaut32","VarI1FromStr",4},{"oleaut32","VarUI1FromI1",2},{"oleaut32","VarUI1FromI2",2},
        {"oleaut32","VarUI1FromUI2",2},{"oleaut32","VarUI1FromI4",2},{"oleaut32","VarUI1FromUI4",2},
        {"oleaut32","VarUI1FromI8",3},{"oleaut32","VarUI1FromUI8",3},{"oleaut32","VarUI1FromInt",2},
        {"oleaut32","VarUI1FromUint",2},{"oleaut32","VarUI1FromR4",2},{"oleaut32","VarUI1FromR8",3},
        {"oleaut32","VarUI1FromCy",3},{"oleaut32","VarUI1FromDate",3},{"oleaut32","VarUI1FromDec",2},
        {"oleaut32","VarUI1FromBool",2},{"oleaut32","VarUI1FromStr",4},{"oleaut32","VarI2FromI1",2},
        {"oleaut32","VarI2FromUI1",2},{"oleaut32","VarI2FromUI2",2},{"oleaut32","VarI2FromI4",2},
        {"oleaut32","VarI2FromUI4",2},{"oleaut32","VarI2FromI8",3},{"oleaut32","VarI2FromUI8",3},
        {"oleaut32","VarI2FromInt",2},{"oleaut32","VarI2FromUint",2},{"oleaut32","VarI2FromR4",2},
        {"oleaut32","VarI2FromR8",3},{"oleaut32","VarI2FromCy",3},{"oleaut32","VarI2FromDate",3},
        {"oleaut32","VarI2FromDec",2},{"oleaut32","VarI2FromBool",2},{"oleaut32","VarI2FromStr",4},
        {"oleaut32","VarUI2FromI1",2},{"oleaut32","VarUI2FromUI1",2},{"oleaut32","VarUI2FromI2",2},
        {"oleaut32","VarUI2FromI4",2},{"oleaut32","VarUI2FromUI4",2},{"oleaut32","VarUI2FromI8",3},
        {"oleaut32","VarUI2FromUI8",3},{"oleaut32","VarUI2FromInt",2},{"oleaut32","VarUI2FromUint",2},
        {"oleaut32","VarUI2FromR4",2},{"oleaut32","VarUI2FromR8",3},{"oleaut32","VarUI2FromCy",3},
        {"oleaut32","VarUI2FromDate",3},{"oleaut32","VarUI2FromDec",2},{"oleaut32","VarUI2FromBool",2},
        {"oleaut32","VarUI2FromStr",4},{"oleaut32","VarI4FromI1",2},{"oleaut32","VarI4FromUI1",2},
        {"oleaut32","VarI4FromI2",2},{"oleaut32","VarI4FromUI2",2},{"oleaut32","VarI4FromUI4",2},
        {"oleaut32","VarI4FromI8",3},{"oleaut32","VarI4FromUI8",3},{"oleaut32","VarI4FromInt",2},
        {"oleaut32","VarI4FromUint",2},{"oleaut32","VarI4FromR4",2},{"oleaut32","VarI4FromR8",3},
        {"oleaut32","VarI4FromCy",3},{"oleaut32","VarI4FromDate",3},{"oleaut32","VarI4FromDec",2},
        {"oleaut32","VarI4FromBool",2},{"oleaut32","VarI4FromStr",4},{"oleaut32","VarUI4FromI1",2},
        {"oleaut32","VarUI4FromUI1",2},{"oleaut32","VarUI4FromI2",2},{"oleaut32","VarUI4FromUI2",2},
        {"oleaut32","VarUI4FromI4",2},{"oleaut32","VarUI4FromI8",3},{"oleaut32","VarUI4FromUI8",3},
        {"oleaut32","VarUI4FromInt",2},{"oleaut32","VarUI4FromUint",2},{"oleaut32","VarUI4FromR4",2},
        {"oleaut32","VarUI4FromR8",3},{"oleaut32","VarUI4FromCy",3},{"oleaut32","VarUI4FromDate",3},
        {"oleaut32","VarUI4FromDec",2},{"oleaut32","VarUI4FromBool",2},{"oleaut32","VarUI4FromStr",4},
        {"oleaut32","VarI8FromI1",2},{"oleaut32","VarI8FromUI1",2},{"oleaut32","VarI8FromI2",2},
        {"oleaut32","VarI8FromUI2",2},{"oleaut32","VarI8FromI4",2},{"oleaut32","VarI8FromUI4",2},
        {"oleaut32","VarI8FromUI8",3},{"oleaut32","VarI8FromInt",2},{"oleaut32","VarI8FromUint",2},
        {"oleaut32","VarI8FromR4",2},{"oleaut32","VarI8FromR8",3},{"oleaut32","VarI8FromCy",3},
        {"oleaut32","VarI8FromDate",3},{"oleaut32","VarI8FromDec",2},{"oleaut32","VarI8FromBool",2},
        {"oleaut32","VarI8FromStr",4},{"oleaut32","VarUI8FromI1",2},{"oleaut32","VarUI8FromUI1",2},
        {"oleaut32","VarUI8FromI2",2},{"oleaut32","VarUI8FromUI2",2},{"oleaut32","VarUI8FromI4",2},
        {"oleaut32","VarUI8FromUI4",2},{"oleaut32","VarUI8FromI8",3},{"oleaut32","VarUI8FromInt",2},
        {"oleaut32","VarUI8FromUint",2},{"oleaut32","VarUI8FromR4",2},{"oleaut32","VarUI8FromR8",3},
        {"oleaut32","VarUI8FromCy",3},{"oleaut32","VarUI8FromDate",3},{"oleaut32","VarUI8FromDec",2},
        {"oleaut32","VarUI8FromBool",2},{"oleaut32","VarUI8FromStr",4},{"oleaut32","VarIntFromI1",2},
        {"oleaut32","VarIntFromUI1",2},{"oleaut32","VarIntFromI2",2},{"oleaut32","VarIntFromUI2",2},
        {"oleaut32","VarIntFromI4",2},{"oleaut32","VarIntFromUI4",2},{"oleaut32","VarIntFromI8",3},
        {"oleaut32","VarIntFromUI8",3},{"oleaut32","VarIntFromUint",2},{"oleaut32","VarIntFromR4",2},
        {"oleaut32","VarIntFromR8",3},{"oleaut32","VarIntFromCy",3},{"oleaut32","VarIntFromDate",3},
        {"oleaut32","VarIntFromDec",2},{"oleaut32","VarIntFromBool",2},{"oleaut32","VarIntFromStr",4},
        {"oleaut32","VarUintFromI1",2},{"oleaut32","VarUintFromUI1",2},{"oleaut32","VarUintFromI2",2},
        {"oleaut32","VarUintFromUI2",2},{"oleaut32","VarUintFromI4",2},{"oleaut32","VarUintFromUI4",2},
        {"oleaut32","VarUintFromI8",3},{"oleaut32","VarUintFromUI8",3},{"oleaut32","VarUintFromInt",2},
        {"oleaut32","VarUintFromR4",2},{"oleaut32","VarUintFromR8",3},{"oleaut32","VarUintFromCy",3},
        {"oleaut32","VarUintFromDate",3},{"oleaut32","VarUintFromDec",2},{"oleaut32","VarUintFromBool",2},
        {"oleaut32","VarUintFromStr",4},{"oleaut32","VarR4FromI1",2},{"oleaut32","VarR4FromUI1",2},
        {"oleaut32","VarR4FromI2",2},{"oleaut32","VarR4FromUI2",2},{"oleaut32","VarR4FromI4",2},
        {"oleaut32","VarR4FromUI4",2},{"oleaut32","VarR4FromI8",3},{"oleaut32","VarR4FromUI8",3},
        {"oleaut32","VarR4FromInt",2},{"oleaut32","VarR4FromUint",2},{"oleaut32","VarR4FromR8",3},
        {"oleaut32","VarR4FromCy",3},{"oleaut32","VarR4FromDate",3},{"oleaut32","VarR4FromDec",2},
        {"oleaut32","VarR4FromBool",2},{"oleaut32","VarR4FromStr",4},{"oleaut32","VarR8FromI1",2},
        {"oleaut32","VarR8FromUI1",2},{"oleaut32","VarR8FromI2",2},{"oleaut32","VarR8FromUI2",2},
        {"oleaut32","VarR8FromI4",2},{"oleaut32","VarR8FromUI4",2},{"oleaut32","VarR8FromI8",3},
        {"oleaut32","VarR8FromUI8",3},{"oleaut32","VarR8FromInt",2},{"oleaut32","VarR8FromUint",2},
        {"oleaut32","VarR8FromR4",2},{"oleaut32","VarR8FromCy",3},{"oleaut32","VarR8FromDate",3},
        {"oleaut32","VarR8FromDec",2},{"oleaut32","VarR8FromBool",2},{"oleaut32","VarR8FromStr",4},
        {"oleaut32","VarCyFromI1",2},{"oleaut32","VarCyFromUI1",2},{"oleaut32","VarCyFromI2",2},
        {"oleaut32","VarCyFromUI2",2},{"oleaut32","VarCyFromI4",2},{"oleaut32","VarCyFromUI4",2},
        {"oleaut32","VarCyFromI8",3},{"oleaut32","VarCyFromUI8",3},{"oleaut32","VarCyFromInt",2},
        {"oleaut32","VarCyFromUint",2},{"oleaut32","VarCyFromR4",2},{"oleaut32","VarCyFromR8",3},
        {"oleaut32","VarCyFromDate",3},{"oleaut32","VarCyFromDec",2},{"oleaut32","VarCyFromBool",2},
        {"oleaut32","VarCyFromStr",4},{"oleaut32","VarDateFromI1",2},{"oleaut32","VarDateFromUI1",2},
        {"oleaut32","VarDateFromI2",2},{"oleaut32","VarDateFromUI2",2},{"oleaut32","VarDateFromI4",2},
        {"oleaut32","VarDateFromUI4",2},{"oleaut32","VarDateFromI8",3},{"oleaut32","VarDateFromUI8",3},
        {"oleaut32","VarDateFromInt",2},{"oleaut32","VarDateFromUint",2},{"oleaut32","VarDateFromR4",2},
        {"oleaut32","VarDateFromR8",3},{"oleaut32","VarDateFromCy",3},{"oleaut32","VarDateFromDec",2},
        {"oleaut32","VarDateFromBool",2},{"oleaut32","VarDateFromStr",4},{"oleaut32","VarDecFromI1",2},
        {"oleaut32","VarDecFromUI1",2},{"oleaut32","VarDecFromI2",2},{"oleaut32","VarDecFromUI2",2},
        {"oleaut32","VarDecFromI4",2},{"oleaut32","VarDecFromUI4",2},{"oleaut32","VarDecFromI8",3},
        {"oleaut32","VarDecFromUI8",3},{"oleaut32","VarDecFromInt",2},{"oleaut32","VarDecFromUint",2},
        {"oleaut32","VarDecFromR4",2},{"oleaut32","VarDecFromR8",3},{"oleaut32","VarDecFromCy",3},
        {"oleaut32","VarDecFromDate",3},{"oleaut32","VarDecFromBool",2},{"oleaut32","VarDecFromStr",4},
        {"oleaut32","VarBoolFromI1",2},{"oleaut32","VarBoolFromUI1",2},{"oleaut32","VarBoolFromI2",2},
        {"oleaut32","VarBoolFromUI2",2},{"oleaut32","VarBoolFromI4",2},{"oleaut32","VarBoolFromUI4",2},
        {"oleaut32","VarBoolFromI8",3},{"oleaut32","VarBoolFromUI8",3},{"oleaut32","VarBoolFromInt",2},
        {"oleaut32","VarBoolFromUint",2},{"oleaut32","VarBoolFromR4",2},{"oleaut32","VarBoolFromR8",3},
        {"oleaut32","VarBoolFromCy",3},{"oleaut32","VarBoolFromDate",3},{"oleaut32","VarBoolFromDec",2},
        {"oleaut32","VarBoolFromStr",4},{"oleaut32","VarBstrFromI1",4},{"oleaut32","VarBstrFromUI1",4},
        {"oleaut32","VarBstrFromI2",4},{"oleaut32","VarBstrFromUI2",4},{"oleaut32","VarBstrFromI4",4},
        {"oleaut32","VarBstrFromUI4",4},{"oleaut32","VarBstrFromI8",5},{"oleaut32","VarBstrFromUI8",5},
        {"oleaut32","VarBstrFromInt",4},{"oleaut32","VarBstrFromUint",4},{"oleaut32","VarBstrFromR4",4},
        {"oleaut32","VarBstrFromR8",5},{"oleaut32","VarBstrFromCy",5},{"oleaut32","VarBstrFromDec",4},
        {"oleaut32","VarBstrFromBool",4},{"oleaut32","VarAnd",3},{"oleaut32","VarOr",3},
        {"oleaut32","VarXor",3},{"oleaut32","VarEqv",3},{"oleaut32","VarImp",3},
        {"oleaut32","VarMod",3},{"oleaut32","VarIDiv",3},{"oleaut32","VarPow",3},
        {"oleaut32","VarInt",2},{"oleaut32","VarFix",2},{"oleaut32","VarRound",3},
        // rpcrt4 (UUID family + RpcStringFree + NdrServerCall)
        {"rpcrt4","UuidCreate",1},{"rpcrt4","UuidCreateSequential",1},
        {"rpcrt4","UuidToStringW",2},{"rpcrt4","UuidToStringA",2},
        {"rpcrt4","UuidFromStringW",2},{"rpcrt4","UuidFromStringA",2},
        {"rpcrt4","UuidEqual",3},{"rpcrt4","UuidIsNil",2},
        {"rpcrt4","UuidHash",2},{"rpcrt4","UuidCompare",3},
        {"rpcrt4","RpcStringFreeW",1},{"rpcrt4","RpcStringFreeA",1},
        {"rpcrt4","NdrServerCall",1},
        {"rpcrt4","UuidCreateNil",1},{"rpcrt4","StringToUuidA",2},{"rpcrt4","StringToUuidW",2},
        {"rpcrt4","RpcStringBindingComposeA",6},{"rpcrt4","RpcStringBindingComposeW",6},{"rpcrt4","RpcStringBindingParseA",6},
        {"rpcrt4","RpcStringBindingParseW",6},{"rpcrt4","RpcBindingFromStringBindingA",2},{"rpcrt4","RpcBindingFromStringBindingW",2},
        {"rpcrt4","RpcBindingToStringBindingA",2},{"rpcrt4","RpcBindingToStringBindingW",2},{"rpcrt4","RpcBindingFree",1},
        {"rpcrt4","RpcBindingCopy",2},{"rpcrt4","RpcBindingReset",1},{"rpcrt4","RpcBindingInqObject",2},
        {"rpcrt4","RpcBindingSetObject",2},{"rpcrt4","RpcBindingSetAuthInfoA",6},{"rpcrt4","RpcBindingSetAuthInfoW",6},
        {"rpcrt4","RpcBindingInqAuthInfoA",6},{"rpcrt4","RpcBindingInqAuthInfoW",6},{"rpcrt4","RpcEpResolveBinding",2},
        {"rpcrt4","RpcNetworkIsProtseqValidA",1},{"rpcrt4","RpcNetworkIsProtseqValidW",1},{"rpcrt4","RpcNetworkInqProtseqsA",1},
        {"rpcrt4","RpcNetworkInqProtseqsW",1},{"rpcrt4","RpcProtseqVectorFreeA",1},{"rpcrt4","RpcProtseqVectorFreeW",1},
        {"rpcrt4","RpcRaiseException",1},{"rpcrt4","NdrClientCall",2},{"rpcrt4","NdrClientCall2",2},
        {"rpcrt4","NdrClientCall3",3},{"rpcrt4","NdrClientCall4",2},{"rpcrt4","NdrAsyncClientCall",2},
        {"rpcrt4","Ndr64AsyncClientCall",2},{"rpcrt4","NdrServerCall2",1},{"rpcrt4","NdrAsyncServerCall",1},
        {"rpcrt4","NdrServerCallAll",1},{"rpcrt4","MIDL_user_allocate",1},{"rpcrt4","MIDL_user_free",1},
        {"rpcrt4","RpcServerUseProtseqEpA",4},{"rpcrt4","RpcServerUseProtseqEpW",4},{"rpcrt4","RpcServerUseProtseqA",3},
        {"rpcrt4","RpcServerUseProtseqW",3},{"rpcrt4","RpcServerRegisterIf",3},{"rpcrt4","RpcServerRegisterIf2",7},
        {"rpcrt4","RpcServerUnregisterIf",3},{"rpcrt4","RpcServerListen",3},{"rpcrt4","RpcServerInqBindings",1},
        {"rpcrt4","RpcMgmtIsServerListening",1},{"rpcrt4","RpcMgmtStopServerListening",1},{"rpcrt4","RpcMgmtWaitServerListen",0},
        {"rpcrt4","RpcMgmtInqStats",2},{"rpcrt4","RpcImpersonateClient",1},{"rpcrt4","RpcRevertToSelf",0},
        {"rpcrt4","RpcTestCancel",0},{"rpcrt4","RpcBindingVectorFree",1},{"rpcrt4","NdrAllocate",2},{"rpcrt4","NdrFree",2},{"rpcrt4","NdrPointerMarshall",3},{"rpcrt4","NdrPointerUnmarshall",4},{"rpcrt4","NdrPointerBufferSize",3},{"rpcrt4","NdrPointerFree",3},{"rpcrt4","NdrConformantStringMarshall",3},{"rpcrt4","NdrConformantStringUnmarshall",4},{"rpcrt4","NdrConformantStringBufferSize",3},{"rpcrt4","NdrConformantStringFree",3},{"rpcrt4","NdrConformantArrayMarshall",3},{"rpcrt4","NdrConformantArrayUnmarshall",4},{"rpcrt4","NdrConformantArrayBufferSize",3},{"rpcrt4","NdrConformantArrayFree",3},{"rpcrt4","NdrVaryingArrayMarshall",3},{"rpcrt4","NdrVaryingArrayUnmarshall",4},{"rpcrt4","NdrVaryingArrayBufferSize",3},{"rpcrt4","NdrVaryingArrayFree",3},{"rpcrt4","NdrFixedArrayMarshall",3},{"rpcrt4","NdrFixedArrayUnmarshall",4},{"rpcrt4","NdrFixedArrayBufferSize",3},{"rpcrt4","NdrFixedArrayFree",3},{"rpcrt4","NdrStructureMarshall",3},{"rpcrt4","NdrStructureUnmarshall",4},{"rpcrt4","NdrStructureBufferSize",3},{"rpcrt4","NdrStructureFree",3},{"rpcrt4","NdrEncapsulatedUnionMarshall",3},{"rpcrt4","NdrEncapsulatedUnionUnmarshall",4},{"rpcrt4","NdrEncapsulatedUnionBufferSize",3},{"rpcrt4","NdrEncapsulatedUnionFree",3},{"rpcrt4","NdrNonEncapsulatedUnionMarshall",3},{"rpcrt4","NdrNonEncapsulatedUnionUnmarshall",4},{"rpcrt4","NdrNonEncapsulatedUnionBufferSize",3},{"rpcrt4","NdrNonEncapsulatedUnionFree",3},{"rpcrt4","NdrSimpleTypeMarshall",3},{"rpcrt4","NdrSimpleTypeUnmarshall",3},{"rpcrt4","NdrContextHandleMarshall",3},{"rpcrt4","NdrContextHandleUnmarshall",3},{"rpcrt4","NdrContextHandleSize",2},{"rpcrt4","NdrOleAllocate",1},{"rpcrt4","NdrOleFree",1},{"rpcrt4","RpcSsAllocate",1},{"rpcrt4","RpcSsFree",1},{"rpcrt4","RpcSmAllocate",2},{"rpcrt4","RpcSmFree",1},{"rpcrt4","RpcSmClientFree",1},{"rpcrt4","RpcSsDestroyClientContext",1},{"rpcrt4","NdrClientInitializeNew",4},{"rpcrt4","NdrClientInitialize",4},{"rpcrt4","NdrServerInitializeNew",3},{"rpcrt4","NdrServerInitialize",3},{"rpcrt4","NdrServerInitializeUnmarshall",3},{"rpcrt4","NdrServerInitializeMarshall",3},{"rpcrt4","NdrGetBuffer",3},{"rpcrt4","NdrNsGetBuffer",3},{"rpcrt4","NdrFreeBuffer",1},{"rpcrt4","NdrSendReceive",2},{"rpcrt4","NdrNsSendReceive",3},{"rpcrt4","NdrConvert",2},{"rpcrt4","NdrClearOutParameters",3},
        // propsys (PropVariantTo* family + property store)
        {"propsys","PropVariantClear",1},{"propsys","PropVariantToUInt32",2},
        {"propsys","PropVariantToInt32",2},{"propsys","PropVariantToUInt64",2},
        {"propsys","PropVariantToInt64",2},{"propsys","PropVariantToDouble",2},
        {"propsys","PropVariantToBoolean",2},{"propsys","PropVariantToString",3},
        {"propsys","PropVariantToStringAlloc",2},{"propsys","PropVariantToBSTR",2},
        {"propsys","PSCreateMemoryPropertyStore",2},
        {"propsys","PSGetPropertyKeyFromName",2},
        // msvbvm60 (VB6 BSTR length helpers)
        {"msvbvm60","__vbaLenBstr",1},{"msvbvm60","__vbaLenBstrB",1},
        // ws2_32 / wsock32 ordinals + legacy async APIs
        {"ws2_32","#1",3},{"ws2_32","#2",3},{"ws2_32","#3",1},{"ws2_32","#4",3},
        {"ws2_32","#5",3},{"ws2_32","#6",3},{"ws2_32","#7",5},{"ws2_32","#8",1},
        {"ws2_32","#9",1},{"ws2_32","#10",3},{"ws2_32","#11",1},{"ws2_32","#12",1},
        {"ws2_32","#13",2},{"ws2_32","#14",1},{"ws2_32","#15",1},{"ws2_32","#16",4},
        {"ws2_32","#17",6},{"ws2_32","#18",5},{"ws2_32","#19",4},{"ws2_32","#20",6},
        {"ws2_32","#21",5},{"ws2_32","#22",2},{"ws2_32","#23",3},{"ws2_32","#51",3},
        {"ws2_32","#52",1},{"ws2_32","#53",1},{"ws2_32","#55",2},{"ws2_32","#56",2},
        {"ws2_32","#57",2},{"ws2_32","#103",5},{"ws2_32","#108",1},{"ws2_32","#111",0},
        {"ws2_32","#112",1},{"ws2_32","#115",2},{"ws2_32","#116",0},{"ws2_32","#151",2},
        {"ws2_32","WSAAsyncGetHostByName",5},{"ws2_32","WSACancelAsyncRequest",1},
        {"ws2_32","getprotobyname",1},
        // Wine wsock32.spec legacy/ordinal surface (wsock32 aliases to
        // ws2_32 above). TransmitFile is the real 7-argument mswsock ABI;
        // Wine's wsock32 forwarder line omits lpTransmitBuffers.
        {"ws2_32","#54",1},{"ws2_32","#101",4},{"ws2_32","#102",7},
        {"ws2_32","#104",5},{"ws2_32","#105",5},{"ws2_32","#106",6},
        {"ws2_32","#107",6},{"ws2_32","#109",1},{"ws2_32","#110",0},
        {"ws2_32","#113",0},{"ws2_32","#114",0},{"ws2_32","#500",0},
        {"ws2_32","#1100",1},{"ws2_32","#1101",1},{"ws2_32","#1102",6},
        {"ws2_32","#1103",6},{"ws2_32","#1104",1},{"ws2_32","#1105",2},
        {"ws2_32","#1106",5},{"ws2_32","#1107",4},{"ws2_32","#1108",1},
        {"ws2_32","#1109",10},{"ws2_32","#1110",10},{"ws2_32","#1111",3},
        {"ws2_32","#1112",3},{"ws2_32","#1113",2},{"ws2_32","#1114",2},
        {"ws2_32","#1115",3},{"ws2_32","#1116",3},{"ws2_32","#1117",6},
        {"ws2_32","#1118",6},{"ws2_32","#1119",7},{"ws2_32","#1120",7},
        {"ws2_32","#1130",3},{"ws2_32","#1140",7},{"ws2_32","#1141",8},
        {"ws2_32","#1142",8},
        {"ws2_32","EnumProtocolsA",3},{"ws2_32","EnumProtocolsW",3},
        {"ws2_32","GetAddressByNameA",10},{"ws2_32","GetAddressByNameW",10},
        {"ws2_32","GetNameByTypeA",3},{"ws2_32","GetNameByTypeW",3},
        {"ws2_32","GetServiceA",7},{"ws2_32","GetServiceW",7},
        {"ws2_32","GetTypeByNameA",2},{"ws2_32","GetTypeByNameW",2},
        {"ws2_32","MigrateWinsockConfiguration",3},
        {"ws2_32","NPLoadNameSpaces",3},{"ws2_32","SetServiceA",6},
        {"ws2_32","SetServiceW",6},{"ws2_32","WEP",0},
        {"ws2_32","WSAAsyncGetHostByAddr",7},
        {"ws2_32","WSAAsyncGetProtoByName",5},
        {"ws2_32","WSAAsyncGetProtoByNumber",5},
        {"ws2_32","WSAAsyncGetServByName",6},
        {"ws2_32","WSAAsyncGetServByPort",6},
        {"ws2_32","WSACancelBlockingCall",0},{"ws2_32","WSAIsBlocking",0},
        {"ws2_32","WSASetBlockingHook",1},{"ws2_32","WSAUnhookBlockingHook",0},
        {"ws2_32","dn_expand",5},{"ws2_32","getnetbyname",1},
        {"ws2_32","getprotobynumber",1},{"ws2_32","inet_network",1},
        {"ws2_32","rcmd",6},{"ws2_32","rexec",6},{"ws2_32","rresvport",1},
        {"ws2_32","s_perror",1},{"ws2_32","sethostname",2},
        // openal32
        {"openal32","alBufferData",5},{"openal32","alDeleteBuffers",2},
        {"openal32","alDeleteSources",2},{"openal32","alDisable",1},
        {"openal32","alDistanceModel",1},{"openal32","alDopplerFactor",1},
        {"openal32","alEnable",1},{"openal32","alGenBuffers",2},
        {"openal32","alGenSources",2},{"openal32","alGetBufferi",3},
        {"openal32","alGetEnumValue",1},{"openal32","alGetError",0},
        {"openal32","alGetListener3f",4},{"openal32","alGetListenerf",2},
        {"openal32","alGetListenerfv",2},{"openal32","alGetProcAddress",1},
        {"openal32","alGetSourcef",3},{"openal32","alGetSourcei",3},
        {"openal32","alGetString",1},{"openal32","alIsBuffer",1},
        {"openal32","alIsEnabled",1},{"openal32","alIsExtensionPresent",1},
        {"openal32","alIsSource",1},{"openal32","alListener3f",4},
        {"openal32","alListenerf",2},{"openal32","alListenerfv",2},
        {"openal32","alSource3f",5},{"openal32","alSourcePause",1},
        {"openal32","alSourcePausev",2},{"openal32","alSourcePlay",1},
        {"openal32","alSourcePlayv",2},{"openal32","alSourceQueueBuffers",3},
        {"openal32","alSourceStop",1},{"openal32","alSourceStopv",2},
        {"openal32","alSourceUnqueueBuffers",3},{"openal32","alSourcef",3},
        {"openal32","alSourcei",3},{"openal32","alSpeedOfSound",1},
        {"openal32","alcCloseDevice",1},{"openal32","alcCreateContext",2},
        {"openal32","alcDestroyContext",1},{"openal32","alcGetError",1},
        {"openal32","alcGetIntegerv",4},{"openal32","alcGetString",2},
        {"openal32","alcMakeContextCurrent",1},{"openal32","alcOpenDevice",1},
        {"openal32","alcProcessContext",1},{"openal32","alcSuspendContext",1},
        {"openal32","trt_openal_pump",1},
        // uxtheme
        {"uxtheme","AllowDarkModeForWindow",2},{"uxtheme","BeginBufferedPaint",5},
        {"uxtheme","BufferedPaintInit",0},{"uxtheme","BufferedPaintSetAlpha",3},
        {"uxtheme","BufferedPaintUnInit",0},{"uxtheme","CloseThemeData",1},
        {"uxtheme","DrawThemeBackground",6},{"uxtheme","DrawThemeBackgroundEx",6},
        {"uxtheme","DrawThemeText",9},{"uxtheme","EnableThemeDialogTexture",2},
        {"uxtheme","EndBufferedPaint",2},{"uxtheme","GetCurrentThemeName",6},
        {"uxtheme","GetThemeBool",5},{"uxtheme","GetThemeColor",5},
        {"uxtheme","GetThemeInt",5},{"uxtheme","GetThemeMargins",7},
        {"uxtheme","GetThemePartSize",7},{"uxtheme","GetThemeSysColor",2},
        {"uxtheme","IsAppThemed",0},{"uxtheme","IsThemeActive",0},
        {"uxtheme","IsThemeBackgroundPartiallyTransparent",3},{"uxtheme","IsThemePartDefined",3},
        {"uxtheme","OpenThemeData",2},{"uxtheme","OpenThemeDataEx",3},
        {"uxtheme","OpenThemeDataForDpi",3},{"uxtheme","SetPreferredAppMode",1},
        {"uxtheme","SetWindowTheme",3},{"uxtheme","ShouldAppsUseDarkMode",0},
        {"uxtheme","#95",4},{"uxtheme","#96",1},{"uxtheme","#98",2},
        {"uxtheme","#104",0},{"uxtheme","#132",0},{"uxtheme","#135",1},
        {"uxtheme","#136",0},
        // d3d12 / d3d12core
        {"d3d12","D3D12CoreCreateLayeredDevice",5},{"d3d12","D3D12CoreGetLayeredDeviceSize",2},
        {"d3d12","D3D12CoreRegisterLayers",2},{"d3d12","D3D12CreateRootSignatureDeserializer",4},
        {"d3d12","D3D12CreateVersionedRootSignatureDeserializer",4},{"d3d12","D3D12EnableExperimentalFeatures",4},
        {"d3d12","D3D12GetDebugInterface",2},{"d3d12","D3D12GetInterface",3},
        {"d3d12","D3D12PIXEventsReplaceBlock",1},{"d3d12","D3D12PIXGetThreadInfo",0},
        {"d3d12","D3D12PIXNotifyWakeFromFenceSignal",1},{"d3d12","D3D12PIXReportCounter",4},
        {"d3d12","D3D12SerializeRootSignature",4},{"d3d12","D3D12SerializeVersionedRootSignature",3},
        {"d3d12","#101",0},{"d3d12","#102",0},{"d3d12","#103",0},
        {"d3d12","#104",0},{"d3d12","#105",0},{"d3d12","#106",0},
        // fmod / fmodL / fmodex / fmodstudio / fmodstudioL
        {"fmod","FMOD_ChannelGroup_AddChannelGroup",2},{"fmod","FMOD_ChannelGroup_SetVolume",2},
        {"fmod","FMOD_Channel_GetPaused",2},{"fmod","FMOD_Channel_GetVolume",2},
        {"fmod","FMOD_Channel_IsPlaying",2},{"fmod","FMOD_Channel_SetFrequency",2},
        {"fmod","FMOD_Channel_SetPaused",2},{"fmod","FMOD_Channel_SetPosition",3},
        {"fmod","FMOD_Channel_SetVolume",2},{"fmod","FMOD_Channel_Stop",1},
        {"fmod","FMOD_Debug_Initialize",3},{"fmod","FMOD_Debug_SetLevel",1},
        {"fmod_event64","FMOD_EventSystem_Create",1},{"fmod","FMOD_Memory_Initialize",4},
        {"fmod","FMOD_Sound_GetLength",3},{"fmod","FMOD_Sound_GetMode",2},
        {"fmod","FMOD_Sound_Release",1},{"fmod","FMOD_Sound_SetMode",2},
        {"fmod","FMOD_System_Close",1},{"fmod","FMOD_System_Create",2},
        {"fmod","FMOD_System_CreateSound",5},{"fmod","FMOD_System_CreateStream",5},
        {"fmod","FMOD_System_GetMasterChannelGroup",2},{"fmod","FMOD_System_Init",4},
        {"fmod","FMOD_System_PlaySound",5},{"fmod","FMOD_System_Release",1},
        {"fmod","FMOD_System_SetDSPBufferSize",3},{"fmod","FMOD_System_SetOutput",2},
        {"fmod","FMOD_System_SetSpeakerMode",2},{"fmod","FMOD_System_Update",1},
        // bink / bink2w32 / bink2w64
        {"bink","BinkAllocateFrameBuffers",2},{"bink","BinkClose",1},
        {"bink","BinkCopyToBuffer",7},{"bink","BinkDoFrame",1},
        {"bink","BinkFreeFrameBuffers",1},{"bink","BinkGetAudioInfo",2},
        {"bink","BinkGetError",0},{"bink","BinkGetFrameNum",1},
        {"bink","BinkGetKeyFrame",3},{"bink","BinkGetRealtime",2},
        {"bink","BinkGetRects",2},{"bink","BinkGetSummary",2},
        {"bink","BinkGetVideoInfo",2},{"bink","BinkGoto",3},
        {"bink","BinkNextFrame",1},{"bink","BinkOpen",2},
        {"bink","BinkOpenDirect",2},{"bink","BinkPause",2},
        {"bink","BinkRegisterFrameBuffers",2},{"bink","BinkSetMixBinVolumes",5},
        {"bink","BinkSetMixBins",4},{"bink","BinkSetPan",3},
        {"bink","BinkSetSoundOnOff",2},{"bink","BinkSetSoundTrack",2},
        {"bink","BinkSetVideoOnOff",2},{"bink","BinkSetVolume",3},
        {"bink","BinkShouldSkip",1},{"bink","BinkWait",1},
        {"bink","BinkBufferClose",1},{"bink","BinkBufferLock",1},
        {"bink","BinkBufferOpen",4},{"bink","BinkBufferUnlock",1},
        {"bink","BinkControlBackgroundIO",2},{"bink","BinkCopyToBufferRect",11},
        {"bink","BinkDoFrameAsyncMulti",3},{"bink","BinkDoFrameAsyncWait",2},
        {"bink","BinkGetFrameBuffersInfo",2},{"bink","BinkOpenDirectSound",2},
        {"bink","BinkOpenWithOptions",3},{"bink","BinkOpenXAudio2",2},
        {"bink","BinkRequestStopAsyncThread",1},{"bink","BinkSetFrameRate",2},
        {"bink","BinkSetIOSize",1},{"bink","BinkSetMemory",2},
        {"bink","BinkSetSoundSystem",2},{"bink","BinkSetSpeakerVolumes",5},
        {"bink","BinkStartAsyncThread",2},{"bink","BinkWaitStopAsyncThread",1},
        // wwise (AkSoundEngine / AkSoundEngineP / AkMemoryMgr / AkStreamMgr / AkMusicEngine)
        {"wwise","AK_SoundEngine_SetGameObjectOutputBusVolume",3},
        {"wwise","AK_MemoryMgr_Init",1},{"wwise","AK_MemoryMgr_Term",0},
        {"wwise","AK_MemoryMgr_Malloc",1},{"wwise","AK_MemoryMgr_Free",1},
        {"wwise","AK_StreamMgr_Create",1},{"wwise","AK_StreamMgr_Destroy",0},
        {"wwise","AK_StreamMgr_SetCurrentLanguage",1},{"wwise","AK_StreamMgr_SetBasePath",1},
        {"wwise","AK_StreamMgr_SetFileLocationResolver",1},
        {"wwise","AK_SoundEngine_Init",2},{"wwise","AK_SoundEngine_Term",0},
        {"wwise","AK_SoundEngine_IsInitialized",0},{"wwise","AK_SoundEngine_RenderAudio",1},
        {"wwise","AK_SoundEngine_GetDefaultInitSettings",1},{"wwise","AK_SoundEngine_GetDefaultPlatformInitSettings",1},
        {"wwise","AK_SoundEngine_RegisterGameObj",2},{"wwise","AK_SoundEngine_UnregisterGameObj",1},
        {"wwise","AK_SoundEngine_UnregisterAllGameObj",0},{"wwise","AK_SoundEngine_SetPosition",2},
        {"wwise","AK_SoundEngine_SetListenerPosition",2},{"wwise","AK_SoundEngine_SetDefaultListeners",2},
        {"wwise","AK_SoundEngine_LoadBank",2},{"wwise","AK_SoundEngine_LoadBankMemory",3},
        {"wwise","AK_SoundEngine_LoadBankMemoryView",3},{"wwise","AK_SoundEngine_LoadBankMemoryCopy",3},
        {"wwise","AK_SoundEngine_LoadBankID",1},{"wwise","AK_SoundEngine_UnloadBank",2},
        {"wwise","AK_SoundEngine_UnloadBankID",2},{"wwise","AK_SoundEngine_ClearBanks",0},
        {"wwise","AK_SoundEngine_PostEvent",5},{"wwise","AK_SoundEngine_PostEventID",5},
        {"wwise","AK_SoundEngine_ExecuteActionOnEvent",5},{"wwise","AK_SoundEngine_StopAll",1},
        {"wwise","AK_SoundEngine_StopPlayingID",3},{"wwise","AK_SoundEngine_SetRTPCValue",5},
        {"wwise","AK_SoundEngine_SetRTPCValueID",5},{"wwise","AK_SoundEngine_SetState",2},
        {"wwise","AK_SoundEngine_SetStateID",2},{"wwise","AK_SoundEngine_SetSwitch",3},
        {"wwise","AK_SoundEngine_SetSwitchID",3},{"wwise","AK_SoundEngine_GetIDFromString",1},
        {"wwise","AK_MusicEngine_Init",1},{"wwise","AK_MusicEngine_Term",0},
        {"wwise","AK_MusicEngine_GetDefaultInitSettings",1},
        {"wwise","CSharp_Init",2},{"wwise","CSharp_Term",0},
        {"wwise","CSharp_RenderAudio",1},{"wwise","CSharp_PostEvent",5},
        {"wwise","CSharp_LoadBank",2},{"wwise","CSharp_LoadBankMemoryView",3},
        // Epic Online Services (EOSSDK-Win64/32-Shipping.dll)
        {"eos","EOS_Initialize",1},{"eos","EOS_Shutdown",0},{"eos","EOS_GetVersion",0},
        {"eos","EOS_EResult_ToString",1},{"eos","EOS_EResult_IsOperationComplete",1},
        {"eos","EOS_Logging_SetCallback",1},{"eos","EOS_Logging_SetLogLevel",2},
        {"eos","EOS_Platform_Create",1},{"eos","EOS_Platform_Release",1},
        {"eos","EOS_Platform_Tick",1},{"eos","EOS_Platform_CheckForLauncherAndRestart",1},
        {"eos","EOS_Platform_SetNetworkStatus",2},{"eos","EOS_Platform_GetNetworkStatus",1},
        {"eos","EOS_Platform_SetApplicationStatus",2},{"eos","EOS_Platform_GetApplicationStatus",1},
        {"eos","EOS_Platform_GetActiveCountryCode",4},{"eos","EOS_Platform_GetActiveLocaleCode",4},
        {"eos","EOS_Platform_GetAuthInterface",1},{"eos","EOS_Platform_GetConnectInterface",1},
        {"eos","EOS_Platform_GetAchievementsInterface",1},{"eos","EOS_Platform_GetStatsInterface",1},
        {"eos","EOS_Platform_GetFriendsInterface",1},{"eos","EOS_Platform_GetUserInfoInterface",1},
        {"eos","EOS_Platform_GetPresenceInterface",1},{"eos","EOS_Platform_GetPlayerDataStorageInterface",1},
        {"eos","EOS_Platform_GetTitleStorageInterface",1},{"eos","EOS_Platform_GetUIInterface",1},
        {"eos","EOS_Platform_GetEcomInterface",1},{"eos","EOS_Platform_GetLobbyInterface",1},
        {"eos","EOS_Platform_GetSessionsInterface",1},{"eos","EOS_Platform_GetMetricsInterface",1},
        {"eos","EOS_Platform_GetP2PInterface",1},{"eos","EOS_Platform_GetLeaderboardsInterface",1},
        {"eos","EOS_Platform_GetProgressionSnapshotInterface",1},{"eos","EOS_Platform_GetReportsInterface",1},
        {"eos","EOS_Platform_GetSanctionsInterface",1},{"eos","EOS_Platform_GetRTCInterface",1},
        {"eos","EOS_Platform_GetModsInterface",1},{"eos","EOS_Platform_GetKWSInterface",1},
        {"eos","EOS_Platform_GetCustomInvitesInterface",1},{"eos","EOS_Platform_GetIntegratedPlatformInterface",1},
        {"eos","EOS_Platform_GetAntiCheatClientInterface",1},
        {"eos","EOS_Auth_Login",4},{"eos","EOS_Auth_GetLoggedInAccountsCount",1},
        {"eos","EOS_Auth_GetLoggedInAccountByIndex",2},{"eos","EOS_Auth_GetLoginStatus",2},
        {"eos","EOS_Auth_AddNotifyLoginStatusChanged",4},{"eos","EOS_Auth_RemoveNotifyLoginStatusChanged",2},
        {"eos","EOS_Connect_Login",4},{"eos","EOS_Connect_GetLoggedInUsersCount",1},
        {"eos","EOS_Connect_GetLoggedInUserByIndex",2},{"eos","EOS_Connect_GetLoginStatus",2},
        {"eos","EOS_Connect_AddNotifyAuthExpiration",4},{"eos","EOS_Connect_RemoveNotifyAuthExpiration",2},
        {"eos","EOS_Connect_AddNotifyLoginStatusChanged",4},{"eos","EOS_Connect_RemoveNotifyLoginStatusChanged",2},
        {"eos","EOS_Ecom_QueryOwnership",4},{"eos","EOS_Achievements_QueryDefinitions",4},
        {"eos","EOS_Achievements_GetAchievementDefinitionCount",2},
        {"eos","EOS_UI_AddNotifyDisplaySettingsUpdated",4},{"eos","EOS_UI_RemoveNotifyDisplaySettingsUpdated",2},
        {"eos","EOS_UI_SetToggleFriendsKey",2},{"eos","EOS_UI_SetDisplayPreference",2},
        {"eos","EOS_UI_GetFriendsVisible",2},{"eos","EOS_Metrics_BeginPlayerSession",2},
        {"eos","EOS_Metrics_EndPlayerSession",2},{"eos","EOS_EpicAccountId_IsValid",1},
        {"eos","EOS_ProductUserId_IsValid",1},{"eos","EOS_EpicAccountId_ToString",3},
        {"eos","EOS_ProductUserId_ToString",3},{"eos","EOS_EpicAccountId_FromString",1},
        {"eos","EOS_ProductUserId_FromString",1},{"eos","EOS_ByteArray_ToString",4},
        // EOS missing families (honest offline, bridge_eos.cpp)
        {"eos","EOS_Auth_Logout",4},{"eos","EOS_Auth_CopyUserAuthToken",3},{"eos","EOS_Auth_Token_Release",1},
        {"eos","EOS_Auth_VerifyUserAuth",4},{"eos","EOS_Auth_QueryIdToken",4},{"eos","EOS_Auth_CopyIdToken",3},
        {"eos","EOS_Auth_IdToken_Release",1},{"eos","EOS_Auth_DeletePersistentAuth",4},
        {"eos","EOS_Auth_LinkAccount",4},{"eos","EOS_Connect_CreateUser",4},{"eos","EOS_Connect_LinkAccount",4},
        {"eos","EOS_Connect_UnlinkAccount",4},{"eos","EOS_Connect_CreateDeviceId",4},
        {"eos","EOS_Connect_DeleteDeviceId",4},{"eos","EOS_Connect_QueryExternalAccountMappings",4},
        {"eos","EOS_Connect_GetExternalAccountMappings",2},{"eos","EOS_Connect_QueryProductUserIdMappings",4},
        {"eos","EOS_Connect_GetProductUserExternalAccountCount",2},
        {"eos","EOS_Connect_CopyProductUserExternalAccountByIndex",3},
        {"eos","EOS_Connect_ExternalAccountInfo_Release",1},{"eos","EOS_Connect_CopyProductUserInfo",3},
        {"eos","EOS_Connect_ProductUserInfo_Release",1},{"eos","EOS_Ecom_QueryEntitlements",4},
        {"eos","EOS_Ecom_GetEntitlementsCount",2},{"eos","EOS_Ecom_CopyEntitlementByIndex",3},
        {"eos","EOS_Ecom_CopyEntitlementById",3},{"eos","EOS_Ecom_Entitlement_Release",1},
        {"eos","EOS_Ecom_QueryEntitlementToken",4},{"eos","EOS_Ecom_RedeemEntitlements",4},
        {"eos","EOS_Ecom_QueryOffers",4},{"eos","EOS_Ecom_GetOfferCount",2},{"eos","EOS_Ecom_CopyOfferByIndex",3},
        {"eos","EOS_Ecom_CopyOfferById",3},{"eos","EOS_Ecom_CatalogOffer_Release",1},
        {"eos","EOS_Ecom_GetOfferItemCount",2},{"eos","EOS_Ecom_CopyOfferItemByIndex",3},
        {"eos","EOS_Ecom_CatalogItem_Release",1},{"eos","EOS_Ecom_Checkout",4},
        {"eos","EOS_Ecom_CopyTransactionById",3},{"eos","EOS_Ecom_Transaction_Release",1},
        {"eos","EOS_Ecom_Transaction_GetEntitlementsCount",2},{"eos","EOS_Ecom_Transaction_CopyEntitlementByIndex",3},
        {"eos","EOS_Ecom_QueryOwnershipToken",4},{"eos","EOS_Achievements_QueryPlayerAchievements",4},
        {"eos","EOS_Achievements_UnlockAchievements",4},
        {"eos","EOS_Achievements_CopyAchievementDefinitionV2ByIndex",3},
        {"eos","EOS_Achievements_CopyAchievementDefinitionV2ByAchievementId",3},
        {"eos","EOS_Achievements_DefinitionV2_Release",1},{"eos","EOS_Achievements_GetPlayerAchievementCount",2},
        {"eos","EOS_Achievements_CopyPlayerAchievementByIndex",3},
        {"eos","EOS_Achievements_PlayerAchievement_Release",1},
        {"eos","EOS_Achievements_AddNotifyAchievementsUnlockedV2",4},
        {"eos","EOS_Achievements_RemoveNotifyAchievementsUnlockedV2",2},{"eos","EOS_Stats_IngestStat",4},
        {"eos","EOS_Stats_QueryStats",4},{"eos","EOS_Stats_GetStatsCount",2},{"eos","EOS_Stats_CopyStatByIndex",3},
        {"eos","EOS_Stats_CopyStatByName",3},{"eos","EOS_Stats_Stat_Release",1},
        {"eos","EOS_Leaderboards_QueryLeaderboardDefinitions",4},
        {"eos","EOS_Leaderboards_GetLeaderboardDefinitionCount",2},
        {"eos","EOS_Leaderboards_CopyLeaderboardDefinitionByIndex",3},{"eos","EOS_Leaderboards_Definition_Release",1},
        {"eos","EOS_Leaderboards_QueryLeaderboardRanks",4},{"eos","EOS_Leaderboards_GetLeaderboardRecordCount",2},
        {"eos","EOS_Leaderboards_CopyLeaderboardRecordByIndex",3},
        {"eos","EOS_Leaderboards_CopyLeaderboardRecordByUserId",3},
        {"eos","EOS_Leaderboards_LeaderboardRecord_Release",1},
        {"eos","EOS_Leaderboards_QueryLeaderboardUserScores",4},
        {"eos","EOS_Leaderboards_GetLeaderboardUserScoreCount",2},
        {"eos","EOS_Leaderboards_CopyLeaderboardUserScoreByIndex",3},
        {"eos","EOS_Leaderboards_LeaderboardUserScore_Release",1},{"eos","EOS_Friends_QueryFriends",4},
        {"eos","EOS_Friends_GetFriendsCount",2},{"eos","EOS_Friends_GetFriendAtIndex",2},
        {"eos","EOS_Friends_GetStatus",2},{"eos","EOS_Friends_SendInvite",4},{"eos","EOS_Friends_AcceptInvite",4},
        {"eos","EOS_Friends_RejectInvite",4},{"eos","EOS_Friends_AddNotifyFriendsUpdate",4},
        {"eos","EOS_Friends_RemoveNotifyFriendsUpdate",2},{"eos","EOS_UserInfo_QueryUserInfo",4},
        {"eos","EOS_UserInfo_CopyUserInfo",3},{"eos","EOS_UserInfo_Release",1},
        {"eos","EOS_UserInfo_QueryUserInfoByDisplayName",4},{"eos","EOS_UserInfo_GetUserInfoCount",2},
        {"eos","EOS_UserInfo_CopyUserInfoByIndex",3},{"eos","EOS_UserInfo_CopyBestDisplayName",3},
        {"eos","EOS_UserInfo_BestDisplayName_Release",1},{"eos","EOS_Presence_QueryPresence",4},
        {"eos","EOS_Presence_HasPresence",2},{"eos","EOS_Presence_CopyPresence",3},
        {"eos","EOS_Presence_Info_Release",1},{"eos","EOS_Presence_CreatePresenceModification",3},
        {"eos","EOS_PresenceModification_SetStatus",2},{"eos","EOS_PresenceModification_SetRawRichText",2},
        {"eos","EOS_PresenceModification_SetData",2},{"eos","EOS_PresenceModification_DeleteData",2},
        {"eos","EOS_PresenceModification_SetJoinInfo",2},{"eos","EOS_PresenceModification_Release",1},
        {"eos","EOS_Presence_SetPresence",4},{"eos","EOS_Presence_AddNotifyOnPresenceChanged",4},
        {"eos","EOS_Presence_RemoveNotifyOnPresenceChanged",2},{"eos","EOS_PlayerDataStorage_QueryFileList",4},
        {"eos","EOS_PlayerDataStorage_GetFileMetadataCount",2},
        {"eos","EOS_PlayerDataStorage_CopyFileMetadataAtIndex",3},
        {"eos","EOS_PlayerDataStorage_CopyFileMetadataByFilename",3},
        {"eos","EOS_PlayerDataStorage_FileMetadata_Release",1},{"eos","EOS_PlayerDataStorage_ReadFile",4},
        {"eos","EOS_PlayerDataStorage_WriteFile",4},{"eos","EOS_PlayerDataStorage_DuplicateFile",4},
        {"eos","EOS_PlayerDataStorage_DeleteFile",4},{"eos","EOS_TitleStorage_QueryFileList",4},
        {"eos","EOS_TitleStorage_GetFileMetadataCount",2},{"eos","EOS_TitleStorage_CopyFileMetadataAtIndex",3},
        {"eos","EOS_TitleStorage_CopyFileMetadataByFilename",3},{"eos","EOS_TitleStorage_FileMetadata_Release",1},
        {"eos","EOS_TitleStorage_ReadFile",4},{"eos","EOS_TitleStorage_DeleteCache",4},
        {"eos","EOS_Lobby_CreateLobby",4},{"eos","EOS_Lobby_DestroyLobby",4},{"eos","EOS_Lobby_JoinLobby",4},
        {"eos","EOS_Lobby_LeaveLobby",4},{"eos","EOS_Lobby_UpdateLobby",4},{"eos","EOS_Lobby_PromoteMember",4},
        {"eos","EOS_Lobby_KickMember",4},{"eos","EOS_Lobby_HardMuteMember",4},
        {"eos","EOS_Lobby_CreateLobbyModification",3},{"eos","EOS_Lobby_CreateLobbySearch",3},
        {"eos","EOS_Lobby_CopyLobbyDetailsHandle",3},{"eos","EOS_Lobby_IsRTCRoomConnected",2},
        {"eos","EOS_LobbyModification_SetBucketId",2},{"eos","EOS_LobbyModification_SetMaxMembers",2},
        {"eos","EOS_LobbyModification_SetPermissionLevel",2},{"eos","EOS_LobbyModification_SetAllowInvites",2},
        {"eos","EOS_LobbyModification_SetEnableRTCRoom",2},{"eos","EOS_LobbyModification_AddAttribute",2},
        {"eos","EOS_LobbyModification_RemoveAttribute",2},{"eos","EOS_LobbyModification_AddMemberAttribute",2},
        {"eos","EOS_LobbyModification_RemoveMemberAttribute",2},{"eos","EOS_LobbyModification_Release",1},
        {"eos","EOS_LobbySearch_SetLobbyId",2},{"eos","EOS_LobbySearch_SetMaxResults",2},
        {"eos","EOS_LobbySearch_SetParameter",2},{"eos","EOS_LobbySearch_SetTargetUserId",2},
        {"eos","EOS_LobbySearch_Find",4},{"eos","EOS_LobbySearch_GetSearchResultCount",2},
        {"eos","EOS_LobbySearch_CopySearchResultByIndex",3},{"eos","EOS_LobbySearch_Release",1},
        {"eos","EOS_LobbyDetails_CopyInfo",3},{"eos","EOS_LobbyDetails_Info_Release",1},
        {"eos","EOS_LobbyDetails_GetMemberCount",2},{"eos","EOS_LobbyDetails_GetMemberByIndex",2},
        {"eos","EOS_LobbyDetails_CopyMemberInfo",3},{"eos","EOS_LobbyDetails_MemberInfo_Release",1},
        {"eos","EOS_LobbyDetails_GetLobbyOwner",2},{"eos","EOS_LobbyDetails_GetAttributeCount",2},
        {"eos","EOS_LobbyDetails_CopyAttributeByIndex",3},{"eos","EOS_LobbyDetails_CopyAttributeByKey",3},
        {"eos","EOS_LobbyDetails_Attribute_Release",1},{"eos","EOS_LobbyDetails_GetMemberAttributeCount",2},
        {"eos","EOS_LobbyDetails_CopyMemberAttributeByIndex",3},{"eos","EOS_LobbyDetails_CopyMemberAttributeByKey",3},
        {"eos","EOS_LobbyDetails_Release",1},{"eos","EOS_Lobby_AddNotifyLobbyUpdate",4},
        {"eos","EOS_Lobby_RemoveNotifyLobbyUpdate",2},{"eos","EOS_Lobby_AddNotifyLobbyMemberUpdate",4},
        {"eos","EOS_Lobby_RemoveNotifyLobbyMemberUpdate",2},{"eos","EOS_Lobby_AddNotifyLobbyMemberStatusReceived",4},
        {"eos","EOS_Lobby_RemoveNotifyLobbyMemberStatusReceived",2},
        {"eos","EOS_Lobby_AddNotifyLobbyInviteReceived",4},{"eos","EOS_Lobby_RemoveNotifyLobbyInviteReceived",2},
        {"eos","EOS_Lobby_AddNotifyLobbyInviteAccepted",4},{"eos","EOS_Lobby_RemoveNotifyLobbyInviteAccepted",2},
        {"eos","EOS_Lobby_AddNotifyJoinLobbyAccepted",4},{"eos","EOS_Lobby_RemoveNotifyJoinLobbyAccepted",2},
        {"eos","EOS_Lobby_AddNotifyLeaveLobbyRequested",4},{"eos","EOS_Lobby_RemoveNotifyLeaveLobbyRequested",2},
        {"eos","EOS_Sessions_CreateSessionModification",3},{"eos","EOS_Sessions_UpdateSession",4},
        {"eos","EOS_Sessions_DestroySession",4},{"eos","EOS_Sessions_JoinSession",4},
        {"eos","EOS_Sessions_StartSession",4},{"eos","EOS_Sessions_EndSession",4},
        {"eos","EOS_Sessions_RegisterPlayers",4},{"eos","EOS_Sessions_UnregisterPlayers",4},
        {"eos","EOS_Sessions_CreateSessionSearch",3},{"eos","EOS_Sessions_CopyActiveSessionHandle",3},
        {"eos","EOS_Sessions_DumpSessionState",2},{"eos","EOS_SessionModification_SetSessionId",2},
        {"eos","EOS_SessionModification_SetHostAddress",2},{"eos","EOS_SessionModification_SetPermissionLevel",2},
        {"eos","EOS_SessionModification_SetJoinInProgressAllowed",2},
        {"eos","EOS_SessionModification_SetMaxPlayers",2},{"eos","EOS_SessionModification_SetSanctionsEnabled",2},
        {"eos","EOS_SessionModification_AddAttribute",2},{"eos","EOS_SessionModification_RemoveAttribute",2},
        {"eos","EOS_SessionModification_Release",1},{"eos","EOS_SessionSearch_SetSessionId",2},
        {"eos","EOS_SessionSearch_SetMaxResults",2},{"eos","EOS_SessionSearch_SetParameter",2},
        {"eos","EOS_SessionSearch_SetTargetUserId",2},{"eos","EOS_SessionSearch_Find",4},
        {"eos","EOS_SessionSearch_GetSearchResultCount",2},{"eos","EOS_SessionSearch_CopySearchResultByIndex",3},
        {"eos","EOS_SessionSearch_Release",1},{"eos","EOS_SessionDetails_CopyInfo",3},
        {"eos","EOS_SessionDetails_Info_Release",1},{"eos","EOS_SessionDetails_GetSessionAttributeCount",2},
        {"eos","EOS_SessionDetails_CopySessionAttributeByIndex",3},
        {"eos","EOS_SessionDetails_CopySessionAttributeByKey",3},{"eos","EOS_SessionDetails_Attribute_Release",1},
        {"eos","EOS_SessionDetails_Release",1},{"eos","EOS_ActiveSession_CopyInfo",3},
        {"eos","EOS_ActiveSession_Info_Release",1},{"eos","EOS_ActiveSession_GetRegisteredPlayerCount",2},
        {"eos","EOS_ActiveSession_GetRegisteredPlayerByIndex",2},{"eos","EOS_ActiveSession_Release",1},
        {"eos","EOS_Sessions_AddNotifySessionInviteReceived",4},
        {"eos","EOS_Sessions_RemoveNotifySessionInviteReceived",2},
        {"eos","EOS_Sessions_AddNotifySessionInviteAccepted",4},
        {"eos","EOS_Sessions_RemoveNotifySessionInviteAccepted",2},
        {"eos","EOS_Sessions_AddNotifyJoinSessionAccepted",4},
        {"eos","EOS_Sessions_RemoveNotifyJoinSessionAccepted",2},{"eos","EOS_P2P_SendPacket",2},
        {"eos","EOS_P2P_AcceptConnection",2},{"eos","EOS_P2P_CloseConnection",2},{"eos","EOS_P2P_CloseConnections",2},
        {"eos","EOS_P2P_ClearPacketQueue",2},{"eos","EOS_P2P_SetRelayControl",2},{"eos","EOS_P2P_SetPortRange",2},
        {"eos","EOS_P2P_QueryNATType",4},{"eos","EOS_P2P_AddNotifyIncomingPacketQueueFull",4},
        {"eos","EOS_P2P_RemoveNotifyIncomingPacketQueueFull",2},{"eos","EOS_P2P_AddNotifyPeerConnectionRequest",4},
        {"eos","EOS_P2P_RemoveNotifyPeerConnectionRequest",2},{"eos","EOS_P2P_AddNotifyPeerConnectionEstablished",4},
        {"eos","EOS_P2P_RemoveNotifyPeerConnectionEstablished",2},
        {"eos","EOS_P2P_AddNotifyPeerConnectionInterrupted",4},
        {"eos","EOS_P2P_RemoveNotifyPeerConnectionInterrupted",2},{"eos","EOS_P2P_AddNotifyPeerConnectionClosed",4},
        {"eos","EOS_P2P_RemoveNotifyPeerConnectionClosed",2},{"eos","EOS_RTC_JoinRoom",4},
        {"eos","EOS_RTC_LeaveRoom",4},{"eos","EOS_RTC_BlockParticipant",4},{"eos","EOS_RTC_SetSetting",2},
        {"eos","EOS_RTC_AddNotifyDisconnected",4},{"eos","EOS_RTC_RemoveNotifyDisconnected",2},
        {"eos","EOS_RTC_AddNotifyParticipantStatusChanged",4},
        {"eos","EOS_RTC_RemoveNotifyParticipantStatusChanged",2},{"eos","EOS_RTC_AddNotifyRoomStatisticsUpdated",4},
        {"eos","EOS_RTC_RemoveNotifyRoomStatisticsUpdated",2},{"eos","EOS_RTCAudio_AddNotifyAudioBeforeRender",4},
        {"eos","EOS_RTCAudio_RemoveNotifyAudioBeforeRender",2},{"eos","EOS_RTCAudio_AddNotifyAudioBeforeSend",4},
        {"eos","EOS_RTCAudio_RemoveNotifyAudioBeforeSend",2},{"eos","EOS_RTCAudio_AddNotifyAudioDevicesChanged",4},
        {"eos","EOS_RTCAudio_RemoveNotifyAudioDevicesChanged",2},{"eos","EOS_RTCAudio_UpdateReceiving",4},
        {"eos","EOS_RTCAudio_UpdateSending",4},{"eos","EOS_RTCAudio_QueryInputDevicesInfo",4},
        {"eos","EOS_RTCAudio_GetInputDevicesCount",2},{"eos","EOS_RTCAudio_CopyInputDeviceInformationByIndex",3},
        {"eos","EOS_RTCAudio_InputDeviceInformation_Release",1},{"eos","EOS_RTCAudio_QueryOutputDevicesInfo",4},
        {"eos","EOS_RTCAudio_GetOutputDevicesCount",2},{"eos","EOS_RTCAudio_CopyOutputDeviceInformationByIndex",3},
        {"eos","EOS_RTCAudio_OutputDeviceInformation_Release",1},{"eos","EOS_RTCData_AddNotifyDataReceived",4},
        {"eos","EOS_RTCData_RemoveNotifyDataReceived",2},{"eos","EOS_RTCData_SendData",4},
        {"eos","EOS_Sanctions_QueryActivePlayerSanctions",4},{"eos","EOS_Sanctions_GetPlayerSanctionCount",2},
        {"eos","EOS_Sanctions_CopyPlayerSanctionByIndex",3},{"eos","EOS_Sanctions_PlayerSanction_Release",1},
        {"eos","EOS_Sanctions_CreatePlayerSanctionAppeal",4},{"eos","EOS_Reports_SendPlayerBehaviorReport",4},
        {"eos","EOS_Mods_EnumerateMods",4},{"eos","EOS_Mods_CopyModInfo",3},{"eos","EOS_Mods_ModInfo_Release",1},
        {"eos","EOS_Mods_InstallMod",4},{"eos","EOS_Mods_UninstallMod",4},{"eos","EOS_Mods_UpdateMod",4},
        {"eos","EOS_CustomInvites_SendCustomInvite",4},{"eos","EOS_CustomInvites_SetCustomInvite",2},
        {"eos","EOS_CustomInvites_FinalizeInvite",2},{"eos","EOS_CustomInvites_RejectInvite",2},
        {"eos","EOS_CustomInvites_AddNotifyCustomInviteReceived",4},
        {"eos","EOS_CustomInvites_RemoveNotifyCustomInviteReceived",2},
        {"eos","EOS_CustomInvites_AddNotifyCustomInviteAccepted",4},
        {"eos","EOS_CustomInvites_RemoveNotifyCustomInviteAccepted",2},
        {"eos","EOS_CustomInvites_AddNotifyRequestToJoinReceived",4},
        {"eos","EOS_CustomInvites_RemoveNotifyRequestToJoinReceived",2},
        {"eos","EOS_ProgressionSnapshot_BeginSnapshot",4},{"eos","EOS_ProgressionSnapshot_AddProgression",2},
        {"eos","EOS_ProgressionSnapshot_SubmitSnapshot",4},{"eos","EOS_ProgressionSnapshot_DeleteSnapshot",4},
        {"eos","EOS_KWS_QueryAgeGate",4},{"eos","EOS_KWS_RequestPermissions",4},
        {"eos","EOS_KWS_GetPermissionsCount",2},{"eos","EOS_KWS_CopyPermissionByKey",3},
        {"eos","EOS_KWS_PermissionStatus_Release",1},{"eos","EOS_KWS_CreateUser",4},
        {"eos","EOS_KWS_UpdateParentEmail",4},{"eos","EOS_UI_ShowFriends",4},{"eos","EOS_UI_HideFriends",4},
        {"eos","EOS_UI_IsFriendsVisible",2},{"eos","EOS_P2P_ReceivePacket",7},
        {"eos","EOS_P2P_GetNextReceivedPacketSize",3},{"eos","EOS_P2P_GetRelayControl",3},
        {"eos","EOS_P2P_GetPortRange",4},{"eos","EOS_P2P_GetNATType",1},{"eos","EOS_Lobby_GetRTCRoomName",4},
        {"eos","EOS_RTC_GetAudioInterface",1},{"eos","EOS_RTC_GetDataInterface",1},
        {"eos","EOS_ContinuanceToken_IsValid",1},
        // GOG Galaxy (Galaxy64.dll / Galaxy.dll)
        {"galaxy","Galaxy_Init",1},{"galaxy","Galaxy_Shutdown",0},
        {"galaxy","Galaxy_ProcessData",0},{"galaxy","Galaxy_IsSignedIn",0},
        {"galaxy","Galaxy_IsLoggedOn",0},
        {"galaxy","?Init@api@galaxy@@YAXAEBUInitOptions@12@@Z",1},
        {"galaxy","?Shutdown@api@galaxy@@YAXXZ",0},
        {"galaxy","?ProcessData@api@galaxy@@YAXXZ",0},
        {"galaxy","?User@api@galaxy@@YAPEAVIUser@12@XZ",0},
        {"galaxy","?Friends@api@galaxy@@YAPEAVIFriends@12@XZ",0},
        {"galaxy","?Stats@api@galaxy@@YAPEAVIStats@12@XZ",0},
        {"galaxy","?Utils@api@galaxy@@YAPEAVIUtils@12@XZ",0},
        {"galaxy","?Apps@api@galaxy@@YAPEAVIApps@12@XZ",0},
        {"galaxy","?Storage@api@galaxy@@YAPEAVIStorage@12@XZ",0},
        // TPM Base Services (tbs.dll)
        {"tbs","Tbsi_Context_Create",2},
        {"tbs","Tbsip_Context_Close",1},
        {"tbs","Tbsi_GetDeviceInfo",2},
        {"tbs","Tbsi_Get_TCG_Log",3},
        // mss32 (Miles Sound System)
        {"mss32","AIL_startup",0},{"mss32","AIL_shutdown",0},
        {"mss32","AIL_open_digital_driver",4},{"mss32","AIL_close_digital_driver",1},
        {"mss32","AIL_allocate_sample_handle",1},{"mss32","AIL_free_sample_handle",1},
        {"mss32","AIL_release_sample_handle",1},
        {"mss32","AIL_load_sample_buffer",4},{"mss32","AIL_set_sample_file",3},
        {"mss32","AIL_set_sample_volume",2},{"mss32","AIL_set_sample_pan",2},
        {"mss32","AIL_set_sample_volume_pan",3},{"mss32","AIL_set_sample_loop_count",2},
        {"mss32","AIL_start_sample",1},{"mss32","AIL_stop_sample",1},
        {"mss32","AIL_end_sample",1},{"mss32","AIL_sample_status",1},
        {"mss32","AIL_service",0},{"mss32","AIL_open_stream",3},
        {"mss32","AIL_close_stream",1},{"mss32","AIL_start_stream",1},
        {"mss32","AIL_pause_stream",2},{"mss32","AIL_stop_stream",1},
        {"mss32","AIL_set_stream_volume",2},{"mss32","AIL_set_stream_volume_pan",3},
        {"mss32","AIL_set_stream_loop_count",2},{"mss32","AIL_stream_status",1},
        {"mss32","AIL_last_error",0},{"mss32","AIL_3D_provider_open",2},
        {"mss32","AIL_3D_provider_close",1},{"mss32","AIL_digital_latency",1},
        {"mss32","AIL_init_sample",2},{"mss32","AIL_resume_sample",1},
        {"mss32","AIL_register_EOB_callback",2},{"mss32","AIL_sample_buffer_available",1},
        {"mss32","AIL_sample_buffer_info",6},{"mss32","AIL_sample_user_data",2},
        {"mss32","AIL_set_sample_user_data",3},{"mss32","AIL_set_sample_buffer_count",2},
        {"mss32","AIL_set_sample_channel_levels",5},{"mss32","AIL_set_sample_playback_rate",2},
        {"mss32","AIL_minimum_sample_buffer_size",3},{"mss32","AIL_mem_alloc_lock_info",3},
        {"mss32","AIL_mem_free_lock",1},
        // Miles core-sample completion (S1)
        {"mss32","AIL_set_error",1},{"mss32","AIL_set_sample_type",3},
        {"mss32","AIL_set_sample_address",3},{"mss32","AIL_set_sample_position",2},
        {"mss32","AIL_sample_position",1},{"mss32","AIL_sample_volume",1},
        {"mss32","AIL_sample_pan",1},{"mss32","AIL_sample_playback_rate",1},
        {"mss32","AIL_sample_loop_count",1},{"mss32","AIL_sample_volume_pan",3},
        {"mss32","AIL_set_sample_volume_level",2},{"mss32","AIL_sample_volume_level",1},
        {"mss32","AIL_sample_channel_levels",3},{"mss32","AIL_set_sample_loop_block",3},
        {"mss32","AIL_register_SOB_callback",2},{"mss32","AIL_register_EOS_callback",2},
        {"mss32","AIL_sample_ms_position",3},{"mss32","AIL_set_sample_ms_position",2},
        {"mss32","AIL_active_sample_count",1},{"mss32","AIL_set_digital_master_volume",2},
        {"mss32","AIL_digital_master_volume",1},{"mss32","AIL_lock",0},
        {"mss32","AIL_unlock",0},
        // mf / mfplat
        {"mf","MFCreateFile",5},{"mf","MFCreateSourceResolver",1},
        // crt thread helpers (cdecl via module_is_cdecl)
        {"msvcrt","_beginthreadex",6},{"msvcrt","_endthreadex",1},
        {"msvcrt","_beginthread",3},{"msvcrt","_endthread",0},
        {"ucrtbase","_beginthreadex",6},{"ucrtbase","_endthreadex",1},
        {"ucrtbase","_beginthread",3},{"ucrtbase","_endthread",0},
        // Vivox / PlayFab honest-offline (bridge_vivox_playfab.cpp)
        {"vx_sdk","vx_get_default_config3",2},
        {"vx_sdk","vx_initialize3",2},
        {"vx_sdk","vx_initialize",0},
        {"vx_sdk","vx_uninitialize",0},
        {"vx_sdk","vx_is_initialized",0},
        {"vx_sdk","vx_get_message",1},
        {"vx_sdk","vx_wait_for_message",1},
        {"vx_sdk","vx_destroy_message",1},
        {"vx_sdk","vx_issue_request3",2},
        {"vx_sdk","vx_issue_request2",1},
        {"vx_sdk","vx_issue_request",1},
        {"vx_sdk","vx_register_message_notification_handler",2},
        {"vx_sdk","vx_unregister_message_notification_handler",2},
        {"vx_sdk","vx_get_error_string",1},
        {"vx_sdk","vx_get_sdk_version_info",0},
        {"vx_sdk","vx_get_sdk_version_info_ex",0},
        {"vx_sdk","vx_get_request_type_string",1},
        {"vx_sdk","vx_get_response_type_string",1},
        {"vx_sdk","vx_get_event_type_string",1},
        {"vx_sdk","vx_get_login_state_string",1},
        {"vx_sdk","vx_get_connection_state_string",1},
        {"vx_sdk","vx_get_log_level_string",1},
        {"vx_sdk","vx_get_time_ms",0},
        {"vx_sdk","vx_get_time_milli_seconds",0},
        {"vx_sdk","vx_get_time_micro_seconds",0},
        {"vx_sdk","vx_sleep_milli_seconds",2},
        {"vx_sdk","vx_strdup",1},
        {"vx_sdk","vx_free",1},
        {"vx_sdk","vx_allocate",1},
        {"vx_sdk","vx_calloc",2},
        {"vx_sdk","vx_reallocate",2},
        {"vx_sdk","vx_unallocate",1},
        {"vx_sdk","vx_allocate_aligned",2},
        {"vx_sdk","vx_unallocate_aligned",1},
        {"vx_sdk","vx_set_force_pooled_allocator",1},
        {"vx_sdk","vx_cookie_create",2},
        {"vx_sdk","vx_cookie_free",1},
        {"vx_sdk","vx_get_available_codecs_mask",0},
        {"vx_sdk","vx_get_default_codecs_mask",0},
        {"vx_sdk","vx_opus_set_bit_rate",1},
        {"vx_sdk","vx_opus_get_bit_rate",1},
        {"vx_sdk","vx_opus_set_complexity",1},
        {"vx_sdk","vx_opus_get_complexity",1},
        {"vx_sdk","vx_opus_set_vbr_mode",1},
        {"vx_sdk","vx_opus_get_vbr_mode",1},
        {"vx_sdk","vx_opus_set_bandwidth",1},
        {"vx_sdk","vx_opus_get_bandwidth",1},
        {"vx_sdk","vx_get_int_var",2},
        {"vx_sdk","vx_set_int_var",2},
        {"vx_sdk","vx_on_application_exit",0},
        {"vx_sdk","vx_get_crash_dump_count",0},
        {"vx_sdk","vx_set_crash_dump_generation_enabled",1},
        {"vx_sdk","vx_get_crash_dump_generation",0},
        {"vx_sdk","vx_read_crash_dump",1},
        {"vx_sdk","vx_get_crash_dump_timestamp",1},
        {"vx_sdk","vx_delete_crash_dump",1},
        {"vx_sdk","vx_register_logging_initialization",6},
        {"vx_sdk","vx_unregister_logging_handler",2},
        {"vx_sdk","vx_get_log_file_path",0},
        {"vx_sdk","vx_set_message_rate_params",3},
        {"vx_sdk","vx_set_default_message_rate_params",0},
        {"vx_sdk","vx_android_set_mic_mute",1},
        {"vx_sdk","vx_set_out_of_process_server_address",2},
        {"vx_sdk","vx_create_account",5},
        {"vx_sdk","vx_debug_call",1},
        {"vx_sdk","vx_get_system_stats",1},
        {"vx_sdk","vx_debug_generate_token",11},
        {"vx_sdk","vx_get_http",6},
        {"vx_sdk","vx_free_http",2},
        {"vx_sdk","vx_apply_font_to_file",3},
        {"vx_sdk","vx_apply_font_to_file_return_energy_ratio",4},
        {"vx_sdk","vx_apply_font_to_vxz_file_return_energy_ratio",4},
        {"vx_sdk","vx_copy_audioBuffer",1},
        {"vx_sdk","vx_get_audioBuffer_duration",1},
        {"vx_sdk","vx_get_audioBuffer_sample_rate",1},
        {"vx_sdk","vx_free_audioBuffer",1},
        {"vx_sdk","vx_export_audioBuffer_to_pcm",3},
        {"vx_sdk","vx_export_audioBuffer_to_wav_file",2},
        {"vx_sdk","vx_export_audioBuffer_to_memory",5},
        {"vx_sdk","vx_request_to_xml",2},
        {"vx_sdk","vx_response_to_xml",2},
        {"vx_sdk","vx_event_to_xml",2},
        {"vx_sdk","vx_xml_to_request",3},
        {"vx_sdk","vx_xml_to_response",3},
        {"vx_sdk","vx_xml_to_event",3},
        {"vx_sdk","vx_get_message_type",1},
        {"vx_sdk","vx_crash_test",1},
        {"vx_sdk","vx_cpumonitor_start",2},
        {"vx_sdk","vx_cpumonitor_stop",0},
        {"vx_sdk","vx_cpumonitor_start_eater",2},
        {"vx_sdk","vx_cpumonitor_stop_eater",0},
        {"vx_sdk","vx_get_dump_memory_interval",0},
        {"vx_sdk","vx_internal_enable_debug_mode_disable_strict_checks",0},
        {"vx_sdk","vx_get_user_uri",3},
        {"vx_sdk","vx_get_general_channel_uri",3},
        {"vx_sdk","vx_get_echo_channel_uri",3},
        {"vx_sdk","vx_get_positional_channel_uri",8},
        {"vx_sdk","vx_uri_to_string",2},
        {"vx_sdk","vx_get_random_user_id",1},
        {"vx_sdk","vx_get_random_user_id_ex",2},
        {"vx_sdk","vx_get_random_channel_uri",2},
        {"vx_sdk","vx_get_random_channel_uri_ex",3},
        {"vx_sdk","vx_req_connector_create_create",1},
        {"vx_sdk","vx_req_connector_initiate_shutdown_create",1},
        {"vx_sdk","vx_req_account_login_create",1},
        {"vx_sdk","vx_req_account_logout_create",1},
        {"vx_sdk","vx_req_account_set_login_properties_create",1},
        {"vx_sdk","vx_req_sessiongroup_create_create",1},
        {"vx_sdk","vx_req_sessiongroup_terminate_create",1},
        {"vx_sdk","vx_req_sessiongroup_add_session_create",1},
        {"vx_sdk","vx_req_sessiongroup_remove_session_create",1},
        {"vx_sdk","vx_req_sessiongroup_set_focus_create",1},
        {"vx_sdk","vx_req_sessiongroup_unset_focus_create",1},
        {"vx_sdk","vx_req_sessiongroup_reset_focus_create",1},
        {"vx_sdk","vx_req_sessiongroup_set_tx_session_create",1},
        {"vx_sdk","vx_req_sessiongroup_set_tx_all_sessions_create",1},
        {"vx_sdk","vx_req_sessiongroup_set_tx_no_session_create",1},
        {"vx_sdk","vx_req_session_create_create",1},
        {"vx_sdk","vx_req_session_media_connect_create",1},
        {"vx_sdk","vx_req_session_media_disconnect_create",1},
        {"vx_sdk","vx_req_session_terminate_create",1},
        {"vx_sdk","vx_req_session_mute_local_speaker_create",1},
        {"vx_sdk","vx_req_session_set_local_speaker_volume_create",1},
        {"vx_sdk","vx_req_session_set_local_render_volume_create",1},
        {"vx_sdk","vx_req_session_channel_invite_user_create",1},
        {"vx_sdk","vx_req_session_set_participant_volume_for_me_create",1},
        {"vx_sdk","vx_req_session_set_participant_mute_for_me_create",1},
        {"vx_sdk","vx_req_session_set_3d_position_create",1},
        {"vx_sdk","vx_req_session_set_voice_font_create",1},
        {"vx_sdk","vx_req_account_channel_get_list_create",1},
        {"vx_sdk","vx_req_account_channel_add_acl_create",1},
        {"vx_sdk","vx_req_account_channel_remove_acl_create",1},
        {"vx_sdk","vx_req_account_channel_get_acl_create",1},
        {"vx_sdk","vx_req_channel_mute_user_create",1},
        {"vx_sdk","vx_req_channel_ban_user_create",1},
        {"vx_sdk","vx_req_channel_get_banned_users_create",1},
        {"vx_sdk","vx_req_channel_kick_user_create",1},
        {"vx_sdk","vx_req_channel_mute_all_users_create",1},
        {"vx_sdk","vx_req_connector_mute_local_mic_create",1},
        {"vx_sdk","vx_req_connector_mute_local_speaker_create",1},
        {"vx_sdk","vx_req_connector_set_local_mic_volume_create",1},
        {"vx_sdk","vx_req_connector_set_local_speaker_volume_create",1},
        {"vx_sdk","vx_req_connector_get_local_audio_info_create",1},
        {"vx_sdk","vx_req_account_buddy_set_create",1},
        {"vx_sdk","vx_req_account_buddy_delete_create",1},
        {"vx_sdk","vx_req_account_list_buddies_and_groups_create",1},
        {"vx_sdk","vx_req_session_send_message_create",1},
        {"vx_sdk","vx_req_account_set_presence_create",1},
        {"vx_sdk","vx_req_account_send_subscription_reply_create",1},
        {"vx_sdk","vx_req_session_send_notification_create",1},
        {"vx_sdk","vx_req_account_create_block_rule_create",1},
        {"vx_sdk","vx_req_account_delete_block_rule_create",1},
        {"vx_sdk","vx_req_account_list_block_rules_create",1},
        {"vx_sdk","vx_req_account_create_auto_accept_rule_create",1},
        {"vx_sdk","vx_req_account_delete_auto_accept_rule_create",1},
        {"vx_sdk","vx_req_account_list_auto_accept_rules_create",1},
        {"vx_sdk","vx_req_account_update_account_create",1},
        {"vx_sdk","vx_req_account_get_account_create",1},
        {"vx_sdk","vx_req_account_send_sms_create",1},
        {"vx_sdk","vx_req_aux_connectivity_info_create",1},
        {"vx_sdk","vx_req_aux_get_render_devices_create",1},
        {"vx_sdk","vx_req_aux_get_capture_devices_create",1},
        {"vx_sdk","vx_req_aux_set_render_device_create",1},
        {"vx_sdk","vx_req_aux_set_capture_device_create",1},
        {"vx_sdk","vx_req_aux_get_mic_level_create",1},
        {"vx_sdk","vx_req_aux_get_speaker_level_create",1},
        {"vx_sdk","vx_req_aux_set_mic_level_create",1},
        {"vx_sdk","vx_req_aux_set_speaker_level_create",1},
        {"vx_sdk","vx_req_aux_render_audio_start_create",1},
        {"vx_sdk","vx_req_aux_render_audio_stop_create",1},
        {"vx_sdk","vx_req_aux_capture_audio_start_create",1},
        {"vx_sdk","vx_req_aux_capture_audio_stop_create",1},
        {"vx_sdk","vx_req_aux_global_monitor_keyboard_mouse_create",1},
        {"vx_sdk","vx_req_aux_set_idle_timeout_create",1},
        {"vx_sdk","vx_req_aux_create_account_create",1},
        {"vx_sdk","vx_req_aux_reactivate_account_create",1},
        {"vx_sdk","vx_req_aux_deactivate_account_create",1},
        {"vx_sdk","vx_req_account_post_crash_dump_create",1},
        {"vx_sdk","vx_req_aux_reset_password_create",1},
        {"vx_sdk","vx_req_sessiongroup_set_session_3d_position_create",1},
        {"vx_sdk","vx_req_account_get_session_fonts_create",1},
        {"vx_sdk","vx_req_account_get_template_fonts_create",1},
        {"vx_sdk","vx_req_aux_start_buffer_capture_create",1},
        {"vx_sdk","vx_req_aux_play_audio_buffer_create",1},
        {"vx_sdk","vx_req_sessiongroup_control_recording_create",1},
        {"vx_sdk","vx_req_sessiongroup_control_playback_create",1},
        {"vx_sdk","vx_req_sessiongroup_set_playback_options_create",1},
        {"vx_sdk","vx_req_session_text_connect_create",1},
        {"vx_sdk","vx_req_session_text_disconnect_create",1},
        {"vx_sdk","vx_req_channel_set_lock_mode_create",1},
        {"vx_sdk","vx_req_aux_render_audio_modify_create",1},
        {"vx_sdk","vx_req_session_send_dtmf_create",1},
        {"vx_sdk","vx_req_aux_set_vad_properties_create",1},
        {"vx_sdk","vx_req_aux_get_vad_properties_create",1},
        {"vx_sdk","vx_req_sessiongroup_control_audio_injection_create",1},
        {"vx_sdk","vx_req_account_channel_change_owner_create",1},
        {"vx_sdk","vx_req_account_send_user_app_data_create",1},
        {"vx_sdk","vx_req_aux_diagnostic_state_dump_create",1},
        {"vx_sdk","vx_req_account_web_call_create",1},
        {"vx_sdk","vx_req_account_anonymous_login_create",1},
        {"vx_sdk","vx_req_account_authtoken_login_create",1},
        {"vx_sdk","vx_req_sessiongroup_get_stats_create",1},
        {"vx_sdk","vx_req_account_send_message_create",1},
        {"vx_sdk","vx_req_aux_notify_application_state_change_create",1},
        {"vx_sdk","vx_req_account_control_communications_create",1},
        {"vx_sdk","vx_req_session_archive_query_create",1},
        {"vx_sdk","vx_req_account_archive_query_create",1},
        {"vx_sdk","vx_req_session_transcription_control_create",1},
        {"vx_sdk","vx_req_aux_get_derumbler_properties_create",1},
        {"vx_sdk","vx_req_aux_set_derumbler_properties_create",1},
        {"vx_sdk","vx_req_session_chat_history_query_create",1},
        {"vx_sdk","vx_req_account_chat_history_query_create",1},
        {"vx_sdk","vx_req_account_chat_history_get_last_read_create",1},
        {"vx_sdk","vx_req_session_edit_message_create",1},
        {"vx_sdk","vx_req_account_edit_message_create",1},
        {"vx_sdk","vx_req_session_delete_message_create",1},
        {"vx_sdk","vx_req_account_delete_message_create",1},
        {"vx_sdk","vx_req_account_get_conversations_create",1},
        {"vx_sdk","vx_req_account_chat_history_set_marker_create",1},
        {"vx_sdk","vx_req_account_safe_voice_update_consent_create",1},
        {"vx_sdk","vx_req_account_safe_voice_get_consent_create",1},
        {"vx_sdk","vx_req_session_set_presence_custom_metadata_create",1},
        {"vx_sdk","vx_req_account_translation_control_create",1},
        {"vx_sdk","vx_req_account_translate_text_create",1},
        {"vx_sdk","vx_state_buddy_contact_create",1},
        {"vx_sdk","vx_state_buddy_contact_free",1},
        {"vx_sdk","vx_state_buddy_contact_list_create",2},
        {"vx_sdk","vx_state_buddy_contact_list_free",2},
        {"vx_sdk","vx_state_buddy_create",1},
        {"vx_sdk","vx_state_buddy_free",1},
        {"vx_sdk","vx_state_buddy_list_create",2},
        {"vx_sdk","vx_state_buddy_list_free",2},
        {"vx_sdk","vx_state_buddy_group_create",1},
        {"vx_sdk","vx_state_buddy_group_free",1},
        {"vx_sdk","vx_state_buddy_group_list_create",2},
        {"vx_sdk","vx_state_buddy_group_list_free",2},
        {"vx_sdk","vx_participant_create",1},
        {"vx_sdk","vx_participant_free",1},
        {"vx_sdk","vx_participant_list_create",2},
        {"vx_sdk","vx_participant_list_free",2},
        {"vx_sdk","vx_state_participant_create",1},
        {"vx_sdk","vx_state_participant_free",1},
        {"vx_sdk","vx_state_participant_list_create",2},
        {"vx_sdk","vx_state_participant_list_free",2},
        {"vx_sdk","vx_state_session_create",1},
        {"vx_sdk","vx_state_session_free",1},
        {"vx_sdk","vx_state_session_list_create",2},
        {"vx_sdk","vx_state_session_list_free",2},
        {"vx_sdk","vx_state_sessiongroup_create",1},
        {"vx_sdk","vx_state_sessiongroup_free",1},
        {"vx_sdk","vx_state_sessiongroup_list_create",2},
        {"vx_sdk","vx_state_sessiongroup_list_free",2},
        {"vx_sdk","vx_state_account_create",1},
        {"vx_sdk","vx_state_account_free",1},
        {"vx_sdk","vx_state_account_list_create",2},
        {"vx_sdk","vx_state_account_list_free",2},
        {"vx_sdk","vx_state_connector_create",1},
        {"vx_sdk","vx_state_connector_free",1},
        {"vx_sdk","vx_state_connector_list_create",2},
        {"vx_sdk","vx_state_connector_list_free",2},
        {"vx_sdk","vx_channel_create",1},
        {"vx_sdk","vx_channel_free",1},
        {"vx_sdk","vx_channel_list_create",2},
        {"vx_sdk","vx_channel_list_free",2},
        {"vx_sdk","vx_voice_font_create",1},
        {"vx_sdk","vx_voice_font_free",1},
        {"vx_sdk","vx_voice_font_list_create",2},
        {"vx_sdk","vx_voice_font_list_free",2},
        {"vx_sdk","vx_block_rule_create",1},
        {"vx_sdk","vx_block_rule_free",1},
        {"vx_sdk","vx_block_rules_create",2},
        {"vx_sdk","vx_block_rules_free",2},
        {"vx_sdk","vx_auto_accept_rule_create",1},
        {"vx_sdk","vx_auto_accept_rule_free",1},
        {"vx_sdk","vx_auto_accept_rules_create",2},
        {"vx_sdk","vx_auto_accept_rules_free",2},
        {"vx_sdk","vx_user_channel_create",1},
        {"vx_sdk","vx_user_channel_free",1},
        {"vx_sdk","vx_user_channels_create",2},
        {"vx_sdk","vx_user_channels_free",2},
        {"vx_sdk","vx_connectivity_test_result_create",2},
        {"vx_sdk","vx_connectivity_test_result_free",1},
        {"vx_sdk","vx_connectivity_test_results_create",2},
        {"vx_sdk","vx_connectivity_test_results_free",2},
        {"vx_sdk","vx_account_create",1},
        {"vx_sdk","vx_account_free",1},
        {"vx_sdk","vx_device_create",1},
        {"vx_sdk","vx_device_free",1},
        {"vx_sdk","vx_devices_create",2},
        {"vx_sdk","vx_devices_free",2},
        {"vx_sdk","vx_buddy_create",1},
        {"vx_sdk","vx_buddy_free",1},
        {"vx_sdk","vx_buddy_list_create",2},
        {"vx_sdk","vx_buddy_list_free",2},
        {"vx_sdk","vx_group_create",1},
        {"vx_sdk","vx_group_free",1},
        {"vx_sdk","vx_group_list_create",2},
        {"vx_sdk","vx_group_list_free",2},
        {"vx_sdk","vx_name_value_pair_create",1},
        {"vx_sdk","vx_name_value_pair_free",1},
        {"vx_sdk","vx_name_value_pairs_create",2},
        {"vx_sdk","vx_name_value_pairs_free",2},
        {"vx_sdk","vx_conversation_create",1},
        {"vx_sdk","vx_conversation_free",1},
        {"vx_sdk","vx_conversation_list_create",2},
        {"vx_sdk","vx_conversation_list_free",2},
        {"vx_sdk","vx_translated_text_create",1},
        {"vx_sdk","vx_translated_text_free",1},
        {"vx_sdk","vx_translated_text_list_create",2},
        {"vx_sdk","vx_translated_text_list_free",2},
        {"vx_sdk","vx_string_list_create",2},
        {"vx_sdk","vx_string_list_free",1},
        {"playfabcore","PFInitialize",1},
        {"playfabcore","PFServicesInitialize",1},
        {"playfabcore","PFUninitializeAsync",1},
        {"playfabcore","PFServicesUninitializeAsync",1},
        {"playfabcore","PFMemSetFunctions",1},
        {"playfabcore","PFServiceConfigCreateHandle",3},
        {"playfabcore","PFServiceConfigDuplicateHandle",2},
        {"playfabcore","PFServiceConfigCloseHandle",1},
        {"playfabcore","PFEntityDuplicateHandle",2},
        {"playfabcore","PFEntityCloseHandle",1},
        {"playfabcore","PFEntityGetEntityKey",2},
        {"playfabcore","PFEntityGetEntityTokenAsync",2},
        {"playfabcore","PFEntityGetEntityTokenGetResultSize",2},
        {"playfabcore","PFEntityGetEntityTokenGetResult",5},
        {"playfabcore","PFAuthenticationLoginWithCustomIDAsync",3},
        {"playfabcore","PFAuthenticationLoginWithCustomIDGetResultSize",2},
        {"playfabcore","PFAuthenticationLoginWithCustomIDGetResult",6},
        {"playfabcore","PFAuthenticationLoginWithXUserAsync",3},
        {"playfabcore","PFAuthenticationLoginWithXUserGetResultSize",2},
        {"playfabcore","PFAuthenticationLoginWithXUserGetResult",6},
        {"playfabcore","PFAuthenticationLoginWithSteamAsync",3},
        {"playfabcore","PFAuthenticationLoginWithSteamGetResultSize",2},
        {"playfabcore","PFAuthenticationLoginWithSteamGetResult",6},
        {"playfabcore","PFAuthenticationLoginWithAppleAsync",3},
        {"playfabcore","PFAuthenticationLoginWithAppleGetResultSize",2},
        {"playfabcore","PFAuthenticationLoginWithAppleGetResult",6},
        {"playfabcore","PFAuthenticationLoginWithGoogleAsync",3},
        {"playfabcore","PFAuthenticationLoginWithGoogleGetResultSize",2},
        {"playfabcore","PFAuthenticationLoginWithGoogleGetResult",6},
        {"playfabcore","PFAuthenticationLoginWithFacebookAsync",3},
        {"playfabcore","PFAuthenticationLoginWithFacebookGetResultSize",2},
        {"playfabcore","PFAuthenticationLoginWithFacebookGetResult",6},
        {"playfabcore","PFAuthenticationLoginWithNintendoAsync",3},
        {"playfabcore","PFAuthenticationLoginWithNintendoGetResultSize",2},
        {"playfabcore","PFAuthenticationLoginWithNintendoGetResult",6},
        {"playfabcore","PFAuthenticationLoginWithPlayStationAsync",3},
        {"playfabcore","PFAuthenticationLoginWithPlayStationGetResultSize",2},
        {"playfabcore","PFAuthenticationLoginWithPlayStationGetResult",6},
        {"playfabcore","PFAuthenticationLoginWithOpenIdConnectAsync",3},
        {"playfabcore","PFAuthenticationLoginWithOpenIdConnectGetResultSize",2},
        {"playfabcore","PFAuthenticationLoginWithOpenIdConnectGetResult",6},
        {"playfabcore","PFAuthenticationLoginWithEmailAddressAsync",3},
        {"playfabcore","PFAuthenticationLoginWithEmailAddressGetResultSize",2},
        {"playfabcore","PFAuthenticationLoginWithEmailAddressGetResult",6},
        {"playfabcore","PFAuthenticationLoginWithAndroidDeviceIDAsync",3},
        {"playfabcore","PFAuthenticationLoginWithAndroidDeviceIDGetResultSize",2},
        {"playfabcore","PFAuthenticationLoginWithAndroidDeviceIDGetResult",6},
        {"playfabcore","PFAuthenticationLoginWithIOSDeviceIDAsync",3},
        {"playfabcore","PFAuthenticationLoginWithIOSDeviceIDGetResultSize",2},
        {"playfabcore","PFAuthenticationLoginWithIOSDeviceIDGetResult",6},
        {"playfabcore","PFAuthenticationServerLoginWithCustomIDAsync",4},
        {"playfabcore","PFAuthenticationServerLoginWithCustomIDGetResultSize",2},
        {"playfabcore","PFAuthenticationServerLoginWithCustomIDGetResult",6},
        {"playfabcore","PFAuthenticationServerLoginWithServerCustomIdAsync",4},
        {"playfabcore","PFAuthenticationServerLoginWithServerCustomIdGetResultSize",2},
        {"playfabcore","PFAuthenticationServerLoginWithServerCustomIdGetResult",6},
        {"playfabmultiplayer","PFMultiplayerInitialize",2},
        {"playfabmultiplayer","PFMultiplayerUninitialize",1},
        {"playfabmultiplayer","PFMultiplayerSetEntityToken",3},
        {"playfabmultiplayer","PFMultiplayerCreateAndJoinLobby",6},
        {"playfabmultiplayer","PFMultiplayerJoinLobby",6},
        {"playfabmultiplayer","PFMultiplayerCreateAndJoinLobbyWithEntityHandle",6},
        {"playfabmultiplayer","PFMultiplayerJoinLobbyWithEntityHandle",6},
        {"playfabmultiplayer","PFMultiplayerFindLobbies",4},
        {"playfabmultiplayer","PFMultiplayerStartProcessingLobbyStateChanges",3},
        {"playfabmultiplayer","PFMultiplayerFinishProcessingLobbyStateChanges",3},
        {"playfabmultiplayer","PFMultiplayerStartProcessingMatchmakingStateChanges",3},
        {"playfabmultiplayer","PFMultiplayerFinishProcessingMatchmakingStateChanges",3},
        {"playfabmultiplayer","PFMultiplayerCreateMatchmakingTicket",5},
        {"playfabmultiplayer","PFMultiplayerCancelMatchmakingTicket",3},
        {"playfabmultiplayer","PFMultiplayerGetErrorMessage",1},
        {"playfabmultiplayer","PFLobbyLeave",3},
        {"playfabmultiplayer","PFLobbyGetConnectionString",2},
        {"playfabmultiplayer","PFLobbyGetLobbyId",2},
        {"playfabmultiplayer","PFLobbyGetMembers",3},
        {"playfabmultiplayer","PFLobbySetCustomContext",2},
        {"playfabmultiplayer","PFLobbyGetCustomContext",2},
        {"party","?GetSingleton@PartyManager@Party@@SAAEAV12@XZ",0},
        {"party","?Initialize@PartyManager@Party@@QEAAIPEBD@Z",1},
        {"party","?Initialize@PartyManager@Party@@QEAAIPEBUPartyInitializationConfiguration@2@@Z",1},
        {"party","?Cleanup@PartyManager@Party@@QEAAXXZ",0},
        {"party","?GetErrorMessage@PartyManager@Party@@SAIIPEAPEBD@Z",2},
        {"party","?CreateLocalUser@PartyManager@Party@@QEAAIPEBD0PEAPEAVPartyLocalUser@2@@Z",3},
        {"party","?CreateLocalUser@PartyManager@Party@@QEAAIPEAUPFEntity@@PEAPEAVPartyLocalUser@2@@Z",2},
        {"party","?CreateLocalUser@PartyManager@Party@@QEAAIPEAXPEAPEAVPartyLocalUser@2@@Z",2},
        {"party","?DestroyLocalUser@PartyManager@Party@@QEAAIPEAVPartyLocalUser@2@PEAX@Z",2},
        {"party","?GetLocalUsers@PartyManager@Party@@QEAAIPEAIPEAPEAVPartyLocalUser@2@@Z",2},
        {"party","?GetLocalDevice@PartyManager@Party@@QEAAIPEAPEAVPartyDevice@2@@Z",1},
        {"party","?CreateNewNetwork@PartyManager@Party@@QEAAIPEBVPartyLocalUser@2@PEBUPartyNetworkConfiguration@2@IPEBUPartyRegion@2@PEBUPartyInvitationConfiguration@2@PEAXPEAUPartyNetworkDescriptor@2@PEAD@Z",8},
        {"party","?ConnectToNetwork@PartyManager@Party@@QEAAIPEBUPartyNetworkDescriptor@2@PEAXPEAPEAVPartyNetwork@2@@Z",3},
        {"party","?StartProcessingStateChanges@PartyManager@Party@@QEAAIPEAIPEAPEBUPartyStateChange@2@@Z",2},
        {"party","?FinishProcessingStateChanges@PartyManager@Party@@QEAAIIPEAPEBUPartyStateChange@2@@Z",2},
        {"party","?SerializeNetworkDescriptor@PartyManager@Party@@SAIPEBUPartyNetworkDescriptor@2@PEADPEAI@Z",3},
        {"party","?DeserializeNetworkDescriptor@PartyManager@Party@@SAIPEBDPEAUPartyNetworkDescriptor@2@@Z",2},
        {"xgameruntime","XAsyncGetStatus",2},{"xgameruntime","XAsyncCancel",1},
    };
    for (size_t i = 0; i < sizeof(k_args) / sizeof(k_args[0]); i++) {
        if (mod_eq(module, k_args[i].mod) && sym_eq(symbol, k_args[i].sym))
            return k_args[i].n;
    }

    // Helper macro for entries
    #define ARGENTRY(mod, sym, n) if (strcasecmp(module, mod) == 0 && strcmp(symbol, sym) == 0) return n;

    // R12 crypt slice 1: bcrypt asymmetric + ncrypt notify (hand entries
    // until gen_abi regen).
    ARGENTRY("delayimp", "__delayLoadHelper2", 2)
    ARGENTRY("delayimp", "__FUnloadDelayLoadedDLL2", 1)
    ARGENTRY("delayimp", "__HrLoadAllImportsForDll", 1)
    ARGENTRY("delayimp", "__pfnDliNotifyHook2", 0)
    ARGENTRY("delayimp", "__pfnDliFailureHook2", 0)
    ARGENTRY("bcrypt", "BCryptImportKeyPair", 7)
    ARGENTRY("bcrypt", "BCryptVerifySignature", 7)
    ARGENTRY("bcrypt", "BCryptSignHash", 8)
    ARGENTRY("bcrypt", "BCryptGenerateKeyPair", 4)
    ARGENTRY("bcrypt", "BCryptFinalizeKeyPair", 2)
    ARGENTRY("bcrypt", "BCryptSecretAgreement", 4)
    ARGENTRY("bcrypt", "BCryptDeriveKey", 7)
    ARGENTRY("bcrypt", "BCryptKeyDerivation", 6)
    ARGENTRY("ncrypt", "NCryptNotifyChangeKey", 3)

    // DirectShow slice 1 (bridge_directshow, R5): stdcall pops for the
    // quartz/devenum/qcap/qedit/amstream/msdmo COM-server surface.
    ARGENTRY("quartz", "DllCanUnloadNow", 0)
    ARGENTRY("quartz", "DllGetClassObject", 3)
    ARGENTRY("quartz", "DllRegisterServer", 0)
    ARGENTRY("quartz", "DllUnregisterServer", 0)
    ARGENTRY("quartz", "DllInstall", 2)
    ARGENTRY("devenum", "DllCanUnloadNow", 0)
    ARGENTRY("devenum", "DllGetClassObject", 3)
    ARGENTRY("devenum", "DllRegisterServer", 0)
    ARGENTRY("devenum", "DllUnregisterServer", 0)
    ARGENTRY("devenum", "DllInstall", 2)
    ARGENTRY("qcap", "DllCanUnloadNow", 0)
    ARGENTRY("qcap", "DllGetClassObject", 3)
    ARGENTRY("qcap", "DllRegisterServer", 0)
    ARGENTRY("qcap", "DllUnregisterServer", 0)
    ARGENTRY("qcap", "DllInstall", 2)
    ARGENTRY("qedit", "DllCanUnloadNow", 0)
    ARGENTRY("qedit", "DllGetClassObject", 3)
    ARGENTRY("qedit", "DllRegisterServer", 0)
    ARGENTRY("qedit", "DllUnregisterServer", 0)
    ARGENTRY("qedit", "DllInstall", 2)
    ARGENTRY("amstream", "DllCanUnloadNow", 0)
    ARGENTRY("amstream", "DllGetClassObject", 3)
    ARGENTRY("amstream", "DllRegisterServer", 0)
    ARGENTRY("amstream", "DllUnregisterServer", 0)
    ARGENTRY("amstream", "DllInstall", 2)
    ARGENTRY("msdmo", "DllCanUnloadNow", 0)
    ARGENTRY("msdmo", "DllGetClassObject", 3)
    ARGENTRY("msdmo", "DllRegisterServer", 0)
    ARGENTRY("msdmo", "DllUnregisterServer", 0)
    ARGENTRY("msdmo", "DllInstall", 2)
    ARGENTRY("quartz", "AMGetErrorTextA", 3)
    ARGENTRY("quartz", "AMGetErrorTextW", 3)
    ARGENTRY("msdmo", "DMOEnum", 7)
    ARGENTRY("msdmo", "DMOGetName", 2)
    ARGENTRY("msdmo", "DMOGetTypes", 7)
    ARGENTRY("msdmo", "DMORegister", 8)
    ARGENTRY("msdmo", "DMOUnregister", 2)

    // R15 MFC/ATL slice 1: x64-spelling mangled names (the x86
    // spellings are answered by the mangled-ABI decoder) plus
    // the ATL C surface (Wine atl110.spec arities). Arity is the
    // explicit argument count; thiscall this is not counted.
    ARGENTRY("mfc140", "??0?$CSimpleStringT@D@ATL@@QEAA@AEBV01@@Z", 1)
    ARGENTRY("mfc140", "??0?$CSimpleStringT@D@ATL@@QEAA@PEAUIAtlStringMgr@1@@Z", 1)
    ARGENTRY("mfc140", "??0?$CSimpleStringT@D@ATL@@QEAA@PEBDHPEAUIAtlStringMgr@1@@Z", 3)
    ARGENTRY("mfc140", "??0?$CSimpleStringT@D@ATL@@QEAA@PEBDPEAUIAtlStringMgr@1@@Z", 2)
    ARGENTRY("mfc140", "??0?$CSimpleStringT@_W@ATL@@QEAA@AEBV01@@Z", 1)
    ARGENTRY("mfc140", "??0?$CSimpleStringT@_W@ATL@@QEAA@PEAUIAtlStringMgr@1@@Z", 1)
    ARGENTRY("mfc140", "??0?$CSimpleStringT@_W@ATL@@QEAA@PEB_WHPEAUIAtlStringMgr@1@@Z", 3)
    ARGENTRY("mfc140", "??0?$CSimpleStringT@_W@ATL@@QEAA@PEB_WPEAUIAtlStringMgr@1@@Z", 2)
    ARGENTRY("mfc140", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAA@AEBV01@@Z", 1)
    ARGENTRY("mfc140", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAA@DH@Z", 2)
    ARGENTRY("mfc140", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAA@PEBDH@Z", 2)
    ARGENTRY("mfc140", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAA@PEBD@Z", 1)
    ARGENTRY("mfc140", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAA@PEBE@Z", 1)
    ARGENTRY("mfc140", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAA@PEB_W@Z", 1)
    ARGENTRY("mfc140", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAA@AEBV01@@Z", 1)
    ARGENTRY("mfc140", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAA@PEBD@Z", 1)
    ARGENTRY("mfc140", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAA@PEBE@Z", 1)
    ARGENTRY("mfc140", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAA@PEB_WH@Z", 2)
    ARGENTRY("mfc140", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAA@PEB_W@Z", 1)
    ARGENTRY("mfc140", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAA@_WH@Z", 2)
    ARGENTRY("mfc140", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??1?$CSimpleStringT@D@ATL@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??1?$CSimpleStringT@_W@ATL@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??4?$CSimpleStringT@D@ATL@@QEAAAEAV01@AEBV01@@Z", 1)
    ARGENTRY("mfc140", "??4?$CSimpleStringT@_W@ATL@@QEAAAEAV01@AEBV01@@Z", 1)
    ARGENTRY("mfc140", "??4?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAAEAV01@AEBV01@@Z", 1)
    ARGENTRY("mfc140", "??4?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAAEAV01@D@Z", 1)
    ARGENTRY("mfc140", "??4?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAAEAV01@PEBD@Z", 1)
    ARGENTRY("mfc140", "??4?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAAEAV01@PEBE@Z", 1)
    ARGENTRY("mfc140", "??4?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAAEAV01@PEB_W@Z", 1)
    ARGENTRY("mfc140", "??4?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAAEAV01@AEBV01@@Z", 1)
    ARGENTRY("mfc140", "??4?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAAEAV01@PEBD@Z", 1)
    ARGENTRY("mfc140", "??4?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAAEAV01@PEBE@Z", 1)
    ARGENTRY("mfc140", "??4?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAAEAV01@PEB_W@Z", 1)
    ARGENTRY("mfc140", "??4?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAAEAV01@_W@Z", 1)
    ARGENTRY("mfc140", "?AllocSysString@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBAPEA_WXZ", 0)
    ARGENTRY("mfc140", "?AllocSysString@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBAPEA_WXZ", 0)
    ARGENTRY("mfc140", "?Append@?$CSimpleStringT@D@ATL@@QEAAXAEBV12@@Z", 1)
    ARGENTRY("mfc140", "?Append@?$CSimpleStringT@D@ATL@@QEAAXPEBDH@Z", 2)
    ARGENTRY("mfc140", "?Append@?$CSimpleStringT@_W@ATL@@QEAAXAEBV12@@Z", 1)
    ARGENTRY("mfc140", "?Append@?$CSimpleStringT@_W@ATL@@QEAAXPEB_WH@Z", 2)
    ARGENTRY("mfc140", "?AppendChar@?$CSimpleStringT@D@ATL@@QEAAXD@Z", 1)
    ARGENTRY("mfc140", "?AppendChar@?$CSimpleStringT@_W@ATL@@QEAAX_W@Z", 1)
    ARGENTRY("mfc140", "?AppendFormat@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXPEBDZZ", 1)
    ARGENTRY("mfc140", "?AppendFormat@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAXPEB_WZZ", 1)
    ARGENTRY("mfc140", "?Compare@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBAHPEBD@Z", 1)
    ARGENTRY("mfc140", "?Compare@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBAHPEB_W@Z", 1)
    ARGENTRY("mfc140", "?CompareNoCase@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBAHPEBD@Z", 1)
    ARGENTRY("mfc140", "?CompareNoCase@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBAHPEB_W@Z", 1)
    ARGENTRY("mfc140", "?Concatenate@?$CSimpleStringT@D@ATL@@SAXAEAV12@PEBDH1H@Z", 4)
    ARGENTRY("mfc140", "?Concatenate@?$CSimpleStringT@_W@ATL@@SAXAEAV12@PEB_WH1H@Z", 4)
    ARGENTRY("mfc140", "?CopyChars@?$CSimpleStringT@D@ATL@@SAXPEAD_KPEBDH@Z", 4)
    ARGENTRY("mfc140", "?CopyChars@?$CSimpleStringT@_W@ATL@@SAXPEA_W_KPEB_WH@Z", 4)
    ARGENTRY("mfc140", "?Delete@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAHHH@Z", 2)
    ARGENTRY("mfc140", "?Delete@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAHHH@Z", 2)
    ARGENTRY("mfc140", "?Empty@?$CSimpleStringT@D@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?Empty@?$CSimpleStringT@_W@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?Find@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBAHDH@Z", 2)
    ARGENTRY("mfc140", "?Find@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBAHPEBDH@Z", 2)
    ARGENTRY("mfc140", "?Find@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBAHPEB_WH@Z", 2)
    ARGENTRY("mfc140", "?Find@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBAH_WH@Z", 2)
    ARGENTRY("mfc140", "?FindOneOf@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBAHPEBD@Z", 1)
    ARGENTRY("mfc140", "?FindOneOf@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBAHPEB_W@Z", 1)
    ARGENTRY("mfc140", "?Format@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXPEBDZZ", 1)
    ARGENTRY("mfc140", "?Format@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAXPEB_WZZ", 1)
    ARGENTRY("mfc140", "?FormatV@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXPEBDPEAD@Z", 2)
    ARGENTRY("mfc140", "?FormatV@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAXPEB_WPEAD@Z", 2)
    ARGENTRY("mfc140", "?FreeExtra@?$CSimpleStringT@D@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?FreeExtra@?$CSimpleStringT@_W@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?GetBuffer@?$CSimpleStringT@D@ATL@@QEAAPEADH@Z", 1)
    ARGENTRY("mfc140", "?GetBuffer@?$CSimpleStringT@D@ATL@@QEAAPEADXZ", 0)
    ARGENTRY("mfc140", "?GetBuffer@?$CSimpleStringT@_W@ATL@@QEAAPEA_WH@Z", 1)
    ARGENTRY("mfc140", "?GetBuffer@?$CSimpleStringT@_W@ATL@@QEAAPEA_WXZ", 0)
    ARGENTRY("mfc140", "?GetBufferSetLength@?$CSimpleStringT@D@ATL@@QEAAPEADH@Z", 1)
    ARGENTRY("mfc140", "?GetBufferSetLength@?$CSimpleStringT@_W@ATL@@QEAAPEA_WH@Z", 1)
    ARGENTRY("mfc140", "?GetLength@?$CSimpleStringT@D@ATL@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?GetLength@?$CSimpleStringT@_W@ATL@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?GetString@?$CSimpleStringT@D@ATL@@QEBAPEBDXZ", 0)
    ARGENTRY("mfc140", "?GetString@?$CSimpleStringT@_W@ATL@@QEBAPEB_WXZ", 0)
    ARGENTRY("mfc140", "?Insert@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAHHD@Z", 2)
    ARGENTRY("mfc140", "?Insert@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAHHPEBD@Z", 2)
    ARGENTRY("mfc140", "?Insert@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAHHPEB_W@Z", 2)
    ARGENTRY("mfc140", "?Insert@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAHH_W@Z", 2)
    ARGENTRY("mfc140", "?IsEmpty@?$CSimpleStringT@D@ATL@@QEBA_NXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@?$CSimpleStringT@_W@ATL@@QEBA_NXZ", 0)
    ARGENTRY("mfc140", "?Left@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBA?AV12@H@Z", 1)
    ARGENTRY("mfc140", "?Left@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBA?AV12@H@Z", 1)
    ARGENTRY("mfc140", "?LoadString@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAHI@Z", 1)
    ARGENTRY("mfc140", "?LoadString@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAHI@Z", 1)
    ARGENTRY("mfc140", "?MakeLower@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?MakeLower@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?MakeReverse@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?MakeReverse@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?MakeUpper@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?MakeUpper@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?Mid@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBA?AV12@HH@Z", 2)
    ARGENTRY("mfc140", "?Mid@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBA?AV12@HH@Z", 2)
    ARGENTRY("mfc140", "?Preallocate@?$CSimpleStringT@D@ATL@@QEAAXH@Z", 1)
    ARGENTRY("mfc140", "?Preallocate@?$CSimpleStringT@_W@ATL@@QEAAXH@Z", 1)
    ARGENTRY("mfc140", "?ReleaseBuffer@?$CSimpleStringT@D@ATL@@QEAAXH@Z", 1)
    ARGENTRY("mfc140", "?ReleaseBuffer@?$CSimpleStringT@_W@ATL@@QEAAXH@Z", 1)
    ARGENTRY("mfc140", "?ReleaseBufferSetLength@?$CSimpleStringT@D@ATL@@QEAAXH@Z", 1)
    ARGENTRY("mfc140", "?ReleaseBufferSetLength@?$CSimpleStringT@_W@ATL@@QEAAXH@Z", 1)
    ARGENTRY("mfc140", "?Remove@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAHD@Z", 1)
    ARGENTRY("mfc140", "?Remove@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAH_W@Z", 1)
    ARGENTRY("mfc140", "?Replace@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAHDD@Z", 2)
    ARGENTRY("mfc140", "?Replace@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAHPEBD0@Z", 2)
    ARGENTRY("mfc140", "?Replace@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAHPEB_W0@Z", 2)
    ARGENTRY("mfc140", "?Replace@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAH_W0@Z", 2)
    ARGENTRY("mfc140", "?Right@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBA?AV12@H@Z", 1)
    ARGENTRY("mfc140", "?Right@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBA?AV12@H@Z", 1)
    ARGENTRY("mfc140", "?SetString@?$CSimpleStringT@D@ATL@@QEAAXPEBDH@Z", 2)
    ARGENTRY("mfc140", "?SetString@?$CSimpleStringT@D@ATL@@QEAAXPEBD@Z", 1)
    ARGENTRY("mfc140", "?SetString@?$CSimpleStringT@_W@ATL@@QEAAXPEB_WH@Z", 2)
    ARGENTRY("mfc140", "?SetString@?$CSimpleStringT@_W@ATL@@QEAAXPEB_W@Z", 1)
    ARGENTRY("mfc140", "?SetSysString@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBAXPEAPEA_W@Z", 1)
    ARGENTRY("mfc140", "?SetSysString@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBAXPEAPEA_W@Z", 1)
    ARGENTRY("mfc140", "?StringLength@?$CSimpleStringT@D@ATL@@SAHPEBD@Z", 1)
    ARGENTRY("mfc140", "?StringLength@?$CSimpleStringT@_W@ATL@@SAHPEB_W@Z", 1)
    ARGENTRY("mfc140", "?StringLengthN@?$CSimpleStringT@D@ATL@@SAHPEBD_K@Z", 2)
    ARGENTRY("mfc140", "?StringLengthN@?$CSimpleStringT@_W@ATL@@SAHPEB_W_K@Z", 2)
    ARGENTRY("mfc140", "?Trim@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?Trim@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?TrimLeft@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?TrimLeft@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?TrimRight@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?TrimRight@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?Truncate@?$CSimpleStringT@D@ATL@@QEAAXH@Z", 1)
    ARGENTRY("mfc140", "?Truncate@?$CSimpleStringT@_W@ATL@@QEAAXH@Z", 1)
    ARGENTRY("mfc140", "??Y?$CSimpleStringT@D@ATL@@QEAAAEAV01@AEBV01@@Z", 1)
    ARGENTRY("mfc140", "??Y?$CSimpleStringT@_W@ATL@@QEAAAEAV01@AEBV01@@Z", 1)
    ARGENTRY("mfc140", "??Y?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAAEAV01@AEBV01@@Z", 1)
    ARGENTRY("mfc140", "??Y?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAAEAV01@D@Z", 1)
    ARGENTRY("mfc140", "??Y?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAAEAV01@PEBD@Z", 1)
    ARGENTRY("mfc140", "??Y?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAAEAV01@AEBV01@@Z", 1)
    ARGENTRY("mfc140", "??Y?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAAEAV01@PEB_W@Z", 1)
    ARGENTRY("mfc140", "??Y?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAAEAV01@_W@Z", 1)
    ARGENTRY("mfc140", "??0CCmdTarget@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??0CDialog@@QEAA@IPEAVCWnd@@@Z", 2)
    ARGENTRY("mfc140", "??0CDialog@@QEAA@PEBDPEAVCWnd@@@Z", 2)
    ARGENTRY("mfc140", "??0CObject@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??0CWinAppEx@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??0CWinApp@@QEAA@PEBD@Z", 1)
    ARGENTRY("mfc140", "??0CWinThread@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??0CWnd@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CCmdTarget@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CDialog@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CObject@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CWinAppEx@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CWinApp@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CWinThread@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CWnd@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "?AfxGetApp@@YAPEAVCWinApp@@XZ", 0)
    ARGENTRY("mfc140", "?AfxGetInstanceHandle@@YAPEAUHINSTANCE__@@XZ", 0)
    ARGENTRY("mfc140", "?AfxGetResourceHandle@@YAPEAUHINSTANCE__@@XZ", 0)
    ARGENTRY("mfc140", "?AfxMessageBox@@YAHPEBDII@Z", 3)
    ARGENTRY("mfc140", "?AfxThrowMemoryException@@YAXXZ", 0)
    ARGENTRY("mfc140", "?AfxThrowNotSupportedException@@YAXXZ", 0)
    ARGENTRY("mfc140", "?AfxThrowResourceException@@YAXXZ", 0)
    ARGENTRY("mfc140", "?AfxWinInit@@YAHPEAUHINSTANCE__@@0PEADH@Z", 4)
    ARGENTRY("mfc140", "?Create@CDialog@@QEAAHIPEAVCWnd@@@Z", 2)
    ARGENTRY("mfc140", "?Create@CDialog@@QEAAHPEBDPEAVCWnd@@@Z", 2)
    ARGENTRY("mfc140", "?Create@CWnd@@UEAAHPEBD0KAEBURECT@@PEAV1@IPEAVCCreateContext@@@Z", 7)
    ARGENTRY("mfc140", "?CreateEx@CWnd@@UEAAHKPEBD0KHHHHPEAUHWND__@@PEAUHMENU__@@PEAX@Z", 11)
    ARGENTRY("mfc140", "?DestroyWindow@CWnd@@QEAAHXZ", 0)
    ARGENTRY("mfc140", "?DoModal@CDialog@@UEAA_JXZ", 0)
    ARGENTRY("mfc140", "?EnableWindow@CWnd@@QEAAXH@Z", 1)
    ARGENTRY("mfc140", "?EndDialog@CDialog@@QEAAXH@Z", 1)
    ARGENTRY("mfc140", "?ExitInstance@CWinApp@@UEAAHXZ", 0)
    ARGENTRY("mfc140", "?GetDlgItem@CWnd@@QEBAPEAV1@H@Z", 1)
    ARGENTRY("mfc140", "?GetSafeHwnd@CWnd@@QEBAPEAUHWND__@@XZ", 0)
    ARGENTRY("mfc140", "?GetWindowTextA@CWnd@@QEBAHPEADH@Z", 2)
    ARGENTRY("mfc140", "?InitInstance@CWinApp@@UEAAHXZ", 0)
    ARGENTRY("mfc140", "?InitInstance@CWinThread@@UEAAHXZ", 0)
    ARGENTRY("mfc140", "?IsWindowVisible@CWnd@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?MessageBoxA@CWnd@@QEAAHPEBD0I@Z", 3)
    ARGENTRY("mfc140", "?OnCancel@CDialog@@UEAAXXZ", 0)
    ARGENTRY("mfc140", "?OnOK@CDialog@@UEAAXXZ", 0)
    ARGENTRY("mfc140", "?PreCreateWindow@CWnd@@UEAAHAEAUtagCREATESTRUCTA@@@Z", 1)
    ARGENTRY("mfc140", "?PreCreateWindow@CWnd@@UEAAHAEAUtagCREATESTRUCTW@@@Z", 1)
    ARGENTRY("mfc140", "?Run@CWinApp@@UEAAHXZ", 0)
    ARGENTRY("mfc140", "?Run@CWinThread@@UEAAHXZ", 0)
    ARGENTRY("mfc140", "?SetWindowTextA@CWnd@@QEAAXPEBD@Z", 1)
    ARGENTRY("mfc140", "?ShowWindow@CWnd@@QEAAHH@Z", 1)
    ARGENTRY("mfc140", "?SubclassWindow@CWnd@@QEAAHPEAUHWND__@@@Z", 1)
    ARGENTRY("mfc140", "?UnsubclassWindow@CWnd@@QEAAPEAUHWND__@@XZ", 0)
    ARGENTRY("mfc140", "?UpdateWindow@CWnd@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "DllCanUnloadNow", 0)
    ARGENTRY("mfc140", "DllGetClassObject", 3)
    ARGENTRY("mfc140", "DllRegisterServer", 0)
    ARGENTRY("mfc140", "DllUnregisterServer", 0)
    ARGENTRY("mfc140", "DllInstall", 2)
    ARGENTRY("mfc140u", "??0?$CSimpleStringT@D@ATL@@QEAA@AEBV01@@Z", 1)
    ARGENTRY("mfc140u", "??0?$CSimpleStringT@D@ATL@@QEAA@PEAUIAtlStringMgr@1@@Z", 1)
    ARGENTRY("mfc140u", "??0?$CSimpleStringT@D@ATL@@QEAA@PEBDHPEAUIAtlStringMgr@1@@Z", 3)
    ARGENTRY("mfc140u", "??0?$CSimpleStringT@D@ATL@@QEAA@PEBDPEAUIAtlStringMgr@1@@Z", 2)
    ARGENTRY("mfc140u", "??0?$CSimpleStringT@_W@ATL@@QEAA@AEBV01@@Z", 1)
    ARGENTRY("mfc140u", "??0?$CSimpleStringT@_W@ATL@@QEAA@PEAUIAtlStringMgr@1@@Z", 1)
    ARGENTRY("mfc140u", "??0?$CSimpleStringT@_W@ATL@@QEAA@PEB_WHPEAUIAtlStringMgr@1@@Z", 3)
    ARGENTRY("mfc140u", "??0?$CSimpleStringT@_W@ATL@@QEAA@PEB_WPEAUIAtlStringMgr@1@@Z", 2)
    ARGENTRY("mfc140u", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAA@AEBV01@@Z", 1)
    ARGENTRY("mfc140u", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAA@DH@Z", 2)
    ARGENTRY("mfc140u", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAA@PEBDH@Z", 2)
    ARGENTRY("mfc140u", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAA@PEBD@Z", 1)
    ARGENTRY("mfc140u", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAA@PEBE@Z", 1)
    ARGENTRY("mfc140u", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAA@PEB_W@Z", 1)
    ARGENTRY("mfc140u", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAA@AEBV01@@Z", 1)
    ARGENTRY("mfc140u", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAA@PEBD@Z", 1)
    ARGENTRY("mfc140u", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAA@PEBE@Z", 1)
    ARGENTRY("mfc140u", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAA@PEB_WH@Z", 2)
    ARGENTRY("mfc140u", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAA@PEB_W@Z", 1)
    ARGENTRY("mfc140u", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAA@_WH@Z", 2)
    ARGENTRY("mfc140u", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1?$CSimpleStringT@D@ATL@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1?$CSimpleStringT@_W@ATL@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??4?$CSimpleStringT@D@ATL@@QEAAAEAV01@AEBV01@@Z", 1)
    ARGENTRY("mfc140u", "??4?$CSimpleStringT@_W@ATL@@QEAAAEAV01@AEBV01@@Z", 1)
    ARGENTRY("mfc140u", "??4?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAAEAV01@AEBV01@@Z", 1)
    ARGENTRY("mfc140u", "??4?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAAEAV01@D@Z", 1)
    ARGENTRY("mfc140u", "??4?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAAEAV01@PEBD@Z", 1)
    ARGENTRY("mfc140u", "??4?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAAEAV01@PEBE@Z", 1)
    ARGENTRY("mfc140u", "??4?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAAEAV01@PEB_W@Z", 1)
    ARGENTRY("mfc140u", "??4?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAAEAV01@AEBV01@@Z", 1)
    ARGENTRY("mfc140u", "??4?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAAEAV01@PEBD@Z", 1)
    ARGENTRY("mfc140u", "??4?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAAEAV01@PEBE@Z", 1)
    ARGENTRY("mfc140u", "??4?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAAEAV01@PEB_W@Z", 1)
    ARGENTRY("mfc140u", "??4?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAAEAV01@_W@Z", 1)
    ARGENTRY("mfc140u", "?AllocSysString@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBAPEA_WXZ", 0)
    ARGENTRY("mfc140u", "?AllocSysString@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBAPEA_WXZ", 0)
    ARGENTRY("mfc140u", "?Append@?$CSimpleStringT@D@ATL@@QEAAXAEBV12@@Z", 1)
    ARGENTRY("mfc140u", "?Append@?$CSimpleStringT@D@ATL@@QEAAXPEBDH@Z", 2)
    ARGENTRY("mfc140u", "?Append@?$CSimpleStringT@_W@ATL@@QEAAXAEBV12@@Z", 1)
    ARGENTRY("mfc140u", "?Append@?$CSimpleStringT@_W@ATL@@QEAAXPEB_WH@Z", 2)
    ARGENTRY("mfc140u", "?AppendChar@?$CSimpleStringT@D@ATL@@QEAAXD@Z", 1)
    ARGENTRY("mfc140u", "?AppendChar@?$CSimpleStringT@_W@ATL@@QEAAX_W@Z", 1)
    ARGENTRY("mfc140u", "?AppendFormat@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXPEBDZZ", 1)
    ARGENTRY("mfc140u", "?AppendFormat@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAXPEB_WZZ", 1)
    ARGENTRY("mfc140u", "?Compare@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBAHPEBD@Z", 1)
    ARGENTRY("mfc140u", "?Compare@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBAHPEB_W@Z", 1)
    ARGENTRY("mfc140u", "?CompareNoCase@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBAHPEBD@Z", 1)
    ARGENTRY("mfc140u", "?CompareNoCase@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBAHPEB_W@Z", 1)
    ARGENTRY("mfc140u", "?Concatenate@?$CSimpleStringT@D@ATL@@SAXAEAV12@PEBDH1H@Z", 4)
    ARGENTRY("mfc140u", "?Concatenate@?$CSimpleStringT@_W@ATL@@SAXAEAV12@PEB_WH1H@Z", 4)
    ARGENTRY("mfc140u", "?CopyChars@?$CSimpleStringT@D@ATL@@SAXPEAD_KPEBDH@Z", 4)
    ARGENTRY("mfc140u", "?CopyChars@?$CSimpleStringT@_W@ATL@@SAXPEA_W_KPEB_WH@Z", 4)
    ARGENTRY("mfc140u", "?Delete@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAHHH@Z", 2)
    ARGENTRY("mfc140u", "?Delete@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAHHH@Z", 2)
    ARGENTRY("mfc140u", "?Empty@?$CSimpleStringT@D@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?Empty@?$CSimpleStringT@_W@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?Find@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBAHDH@Z", 2)
    ARGENTRY("mfc140u", "?Find@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBAHPEBDH@Z", 2)
    ARGENTRY("mfc140u", "?Find@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBAHPEB_WH@Z", 2)
    ARGENTRY("mfc140u", "?Find@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBAH_WH@Z", 2)
    ARGENTRY("mfc140u", "?FindOneOf@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBAHPEBD@Z", 1)
    ARGENTRY("mfc140u", "?FindOneOf@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBAHPEB_W@Z", 1)
    ARGENTRY("mfc140u", "?Format@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXPEBDZZ", 1)
    ARGENTRY("mfc140u", "?Format@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAXPEB_WZZ", 1)
    ARGENTRY("mfc140u", "?FormatV@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXPEBDPEAD@Z", 2)
    ARGENTRY("mfc140u", "?FormatV@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAXPEB_WPEAD@Z", 2)
    ARGENTRY("mfc140u", "?FreeExtra@?$CSimpleStringT@D@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?FreeExtra@?$CSimpleStringT@_W@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?GetBuffer@?$CSimpleStringT@D@ATL@@QEAAPEADH@Z", 1)
    ARGENTRY("mfc140u", "?GetBuffer@?$CSimpleStringT@D@ATL@@QEAAPEADXZ", 0)
    ARGENTRY("mfc140u", "?GetBuffer@?$CSimpleStringT@_W@ATL@@QEAAPEA_WH@Z", 1)
    ARGENTRY("mfc140u", "?GetBuffer@?$CSimpleStringT@_W@ATL@@QEAAPEA_WXZ", 0)
    ARGENTRY("mfc140u", "?GetBufferSetLength@?$CSimpleStringT@D@ATL@@QEAAPEADH@Z", 1)
    ARGENTRY("mfc140u", "?GetBufferSetLength@?$CSimpleStringT@_W@ATL@@QEAAPEA_WH@Z", 1)
    ARGENTRY("mfc140u", "?GetLength@?$CSimpleStringT@D@ATL@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?GetLength@?$CSimpleStringT@_W@ATL@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?GetString@?$CSimpleStringT@D@ATL@@QEBAPEBDXZ", 0)
    ARGENTRY("mfc140u", "?GetString@?$CSimpleStringT@_W@ATL@@QEBAPEB_WXZ", 0)
    ARGENTRY("mfc140u", "?Insert@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAHHD@Z", 2)
    ARGENTRY("mfc140u", "?Insert@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAHHPEBD@Z", 2)
    ARGENTRY("mfc140u", "?Insert@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAHHPEB_W@Z", 2)
    ARGENTRY("mfc140u", "?Insert@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAHH_W@Z", 2)
    ARGENTRY("mfc140u", "?IsEmpty@?$CSimpleStringT@D@ATL@@QEBA_NXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@?$CSimpleStringT@_W@ATL@@QEBA_NXZ", 0)
    ARGENTRY("mfc140u", "?Left@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBA?AV12@H@Z", 1)
    ARGENTRY("mfc140u", "?Left@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBA?AV12@H@Z", 1)
    ARGENTRY("mfc140u", "?LoadString@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAHI@Z", 1)
    ARGENTRY("mfc140u", "?LoadString@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAHI@Z", 1)
    ARGENTRY("mfc140u", "?MakeLower@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?MakeLower@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?MakeReverse@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?MakeReverse@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?MakeUpper@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?MakeUpper@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?Mid@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBA?AV12@HH@Z", 2)
    ARGENTRY("mfc140u", "?Mid@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBA?AV12@HH@Z", 2)
    ARGENTRY("mfc140u", "?Preallocate@?$CSimpleStringT@D@ATL@@QEAAXH@Z", 1)
    ARGENTRY("mfc140u", "?Preallocate@?$CSimpleStringT@_W@ATL@@QEAAXH@Z", 1)
    ARGENTRY("mfc140u", "?ReleaseBuffer@?$CSimpleStringT@D@ATL@@QEAAXH@Z", 1)
    ARGENTRY("mfc140u", "?ReleaseBuffer@?$CSimpleStringT@_W@ATL@@QEAAXH@Z", 1)
    ARGENTRY("mfc140u", "?ReleaseBufferSetLength@?$CSimpleStringT@D@ATL@@QEAAXH@Z", 1)
    ARGENTRY("mfc140u", "?ReleaseBufferSetLength@?$CSimpleStringT@_W@ATL@@QEAAXH@Z", 1)
    ARGENTRY("mfc140u", "?Remove@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAHD@Z", 1)
    ARGENTRY("mfc140u", "?Remove@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAH_W@Z", 1)
    ARGENTRY("mfc140u", "?Replace@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAHDD@Z", 2)
    ARGENTRY("mfc140u", "?Replace@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAHPEBD0@Z", 2)
    ARGENTRY("mfc140u", "?Replace@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAHPEB_W0@Z", 2)
    ARGENTRY("mfc140u", "?Replace@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAH_W0@Z", 2)
    ARGENTRY("mfc140u", "?Right@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBA?AV12@H@Z", 1)
    ARGENTRY("mfc140u", "?Right@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBA?AV12@H@Z", 1)
    ARGENTRY("mfc140u", "?SetString@?$CSimpleStringT@D@ATL@@QEAAXPEBDH@Z", 2)
    ARGENTRY("mfc140u", "?SetString@?$CSimpleStringT@D@ATL@@QEAAXPEBD@Z", 1)
    ARGENTRY("mfc140u", "?SetString@?$CSimpleStringT@_W@ATL@@QEAAXPEB_WH@Z", 2)
    ARGENTRY("mfc140u", "?SetString@?$CSimpleStringT@_W@ATL@@QEAAXPEB_W@Z", 1)
    ARGENTRY("mfc140u", "?SetSysString@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBAXPEAPEA_W@Z", 1)
    ARGENTRY("mfc140u", "?SetSysString@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBAXPEAPEA_W@Z", 1)
    ARGENTRY("mfc140u", "?StringLength@?$CSimpleStringT@D@ATL@@SAHPEBD@Z", 1)
    ARGENTRY("mfc140u", "?StringLength@?$CSimpleStringT@_W@ATL@@SAHPEB_W@Z", 1)
    ARGENTRY("mfc140u", "?StringLengthN@?$CSimpleStringT@D@ATL@@SAHPEBD_K@Z", 2)
    ARGENTRY("mfc140u", "?StringLengthN@?$CSimpleStringT@_W@ATL@@SAHPEB_W_K@Z", 2)
    ARGENTRY("mfc140u", "?Trim@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?Trim@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?TrimLeft@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?TrimLeft@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?TrimRight@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?TrimRight@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?Truncate@?$CSimpleStringT@D@ATL@@QEAAXH@Z", 1)
    ARGENTRY("mfc140u", "?Truncate@?$CSimpleStringT@_W@ATL@@QEAAXH@Z", 1)
    ARGENTRY("mfc140u", "??Y?$CSimpleStringT@D@ATL@@QEAAAEAV01@AEBV01@@Z", 1)
    ARGENTRY("mfc140u", "??Y?$CSimpleStringT@_W@ATL@@QEAAAEAV01@AEBV01@@Z", 1)
    ARGENTRY("mfc140u", "??Y?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAAEAV01@AEBV01@@Z", 1)
    ARGENTRY("mfc140u", "??Y?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAAEAV01@D@Z", 1)
    ARGENTRY("mfc140u", "??Y?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAAEAV01@PEBD@Z", 1)
    ARGENTRY("mfc140u", "??Y?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAAEAV01@AEBV01@@Z", 1)
    ARGENTRY("mfc140u", "??Y?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAAEAV01@PEB_W@Z", 1)
    ARGENTRY("mfc140u", "??Y?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAAEAV01@_W@Z", 1)
    ARGENTRY("mfc140u", "??0CCmdTarget@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??0CDialog@@QEAA@IPEAVCWnd@@@Z", 2)
    ARGENTRY("mfc140u", "??0CDialog@@QEAA@PEB_WPEAVCWnd@@@Z", 2)
    ARGENTRY("mfc140u", "??0CObject@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??0CWinAppEx@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??0CWinApp@@QEAA@PEB_W@Z", 1)
    ARGENTRY("mfc140u", "??0CWinThread@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??0CWnd@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CCmdTarget@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CDialog@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CObject@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CWinAppEx@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CWinApp@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CWinThread@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CWnd@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "?AfxGetApp@@YAPEAVCWinApp@@XZ", 0)
    ARGENTRY("mfc140u", "?AfxGetInstanceHandle@@YAPEAUHINSTANCE__@@XZ", 0)
    ARGENTRY("mfc140u", "?AfxGetResourceHandle@@YAPEAUHINSTANCE__@@XZ", 0)
    ARGENTRY("mfc140u", "?AfxMessageBox@@YAHPEB_WII@Z", 3)
    ARGENTRY("mfc140u", "?AfxThrowMemoryException@@YAXXZ", 0)
    ARGENTRY("mfc140u", "?AfxThrowNotSupportedException@@YAXXZ", 0)
    ARGENTRY("mfc140u", "?AfxThrowResourceException@@YAXXZ", 0)
    ARGENTRY("mfc140u", "?AfxWinInit@@YAHPEAUHINSTANCE__@@0PEA_WH@Z", 4)
    ARGENTRY("mfc140u", "?Create@CDialog@@QEAAHIPEAVCWnd@@@Z", 2)
    ARGENTRY("mfc140u", "?Create@CDialog@@QEAAHPEB_WPEAVCWnd@@@Z", 2)
    ARGENTRY("mfc140u", "?Create@CWnd@@UEAAHPEB_W0KAEBURECT@@PEAV1@IPEAVCCreateContext@@@Z", 7)
    ARGENTRY("mfc140u", "?CreateEx@CWnd@@UEAAHKPEB_W0KHHHHPEAUHWND__@@PEAUHMENU__@@PEAX@Z", 11)
    ARGENTRY("mfc140u", "?DestroyWindow@CWnd@@QEAAHXZ", 0)
    ARGENTRY("mfc140u", "?DoModal@CDialog@@UEAA_JXZ", 0)
    ARGENTRY("mfc140u", "?EnableWindow@CWnd@@QEAAXH@Z", 1)
    ARGENTRY("mfc140u", "?EndDialog@CDialog@@QEAAXH@Z", 1)
    ARGENTRY("mfc140u", "?ExitInstance@CWinApp@@UEAAHXZ", 0)
    ARGENTRY("mfc140u", "?GetDlgItem@CWnd@@QEBAPEAV1@H@Z", 1)
    ARGENTRY("mfc140u", "?GetSafeHwnd@CWnd@@QEBAPEAUHWND__@@XZ", 0)
    ARGENTRY("mfc140u", "?GetWindowTextW@CWnd@@QEBAHPEA_WH@Z", 2)
    ARGENTRY("mfc140u", "?InitInstance@CWinApp@@UEAAHXZ", 0)
    ARGENTRY("mfc140u", "?InitInstance@CWinThread@@UEAAHXZ", 0)
    ARGENTRY("mfc140u", "?IsWindowVisible@CWnd@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?MessageBoxW@CWnd@@QEAAHPEB_W0I@Z", 3)
    ARGENTRY("mfc140u", "?OnCancel@CDialog@@UEAAXXZ", 0)
    ARGENTRY("mfc140u", "?OnOK@CDialog@@UEAAXXZ", 0)
    ARGENTRY("mfc140u", "?PreCreateWindow@CWnd@@UEAAHAEAUtagCREATESTRUCTA@@@Z", 1)
    ARGENTRY("mfc140u", "?PreCreateWindow@CWnd@@UEAAHAEAUtagCREATESTRUCTW@@@Z", 1)
    ARGENTRY("mfc140u", "?Run@CWinApp@@UEAAHXZ", 0)
    ARGENTRY("mfc140u", "?Run@CWinThread@@UEAAHXZ", 0)
    ARGENTRY("mfc140u", "?SetWindowTextW@CWnd@@QEAAXPEB_W@Z", 1)
    ARGENTRY("mfc140u", "?ShowWindow@CWnd@@QEAAHH@Z", 1)
    ARGENTRY("mfc140u", "?SubclassWindow@CWnd@@QEAAHPEAUHWND__@@@Z", 1)
    ARGENTRY("mfc140u", "?UnsubclassWindow@CWnd@@QEAAPEAUHWND__@@XZ", 0)
    ARGENTRY("mfc140u", "?UpdateWindow@CWnd@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "DllCanUnloadNow", 0)
    ARGENTRY("mfc140u", "DllGetClassObject", 3)
    ARGENTRY("mfc140u", "DllRegisterServer", 0)
    ARGENTRY("mfc140u", "DllUnregisterServer", 0)
    ARGENTRY("mfc140u", "DllInstall", 2)
    ARGENTRY("atl140", "DllCanUnloadNow", 0)
    ARGENTRY("atl140", "DllGetClassObject", 3)
    ARGENTRY("atl140", "DllRegisterServer", 0)
    ARGENTRY("atl140", "DllUnregisterServer", 0)
    ARGENTRY("atl140", "AtlAdvise", 4)
    ARGENTRY("atl140", "AtlUnadvise", 3)
    ARGENTRY("atl140", "AtlFreeMarshalStream", 1)
    ARGENTRY("atl140", "AtlMarshalPtrInProc", 3)
    ARGENTRY("atl140", "AtlUnmarshalPtr", 3)
    ARGENTRY("atl140", "AtlComModuleGetClassObject", 4)
    ARGENTRY("atl140", "AtlComModuleRegisterClassObjects", 3)
    ARGENTRY("atl140", "AtlComModuleRegisterServer", 3)
    ARGENTRY("atl140", "AtlRegisterTypeLib", 2)
    ARGENTRY("atl140", "AtlComModuleRevokeClassObjects", 1)
    ARGENTRY("atl140", "AtlComModuleUnregisterServer", 3)
    ARGENTRY("atl140", "AtlUpdateRegistryFromResourceD", 5)
    ARGENTRY("atl140", "AtlWaitWithMessageLoop", 1)
    ARGENTRY("atl140", "AtlCreateTargetDC", 2)
    ARGENTRY("atl140", "AtlHiMetricToPixel", 2)
    ARGENTRY("atl140", "AtlPixelToHiMetric", 2)
    ARGENTRY("atl140", "AtlComPtrAssign", 2)
    ARGENTRY("atl140", "AtlComQIPtrAssign", 3)
    ARGENTRY("atl140", "AtlInternalQueryInterface", 4)
    ARGENTRY("atl140", "AtlGetVersion", 1)
    ARGENTRY("atl140", "AtlAxDialogBoxW", 5)
    ARGENTRY("atl140", "AtlAxDialogBoxA", 5)
    ARGENTRY("atl140", "AtlAxCreateDialogW", 5)
    ARGENTRY("atl140", "AtlAxCreateDialogA", 5)
    ARGENTRY("atl140", "AtlAxCreateControl", 4)
    ARGENTRY("atl140", "AtlAxCreateControlEx", 7)
    ARGENTRY("atl140", "AtlAxAttachControl", 3)
    ARGENTRY("atl140", "AtlAxWinInit", 0)
    ARGENTRY("atl140", "AtlWinModuleAddCreateWndData", 3)
    ARGENTRY("atl140", "AtlWinModuleExtractCreateWndData", 1)
    ARGENTRY("atl140", "AtlAxGetControl", 2)
    ARGENTRY("atl140", "AtlAxGetHost", 2)
    ARGENTRY("atl140", "AtlRegisterClassCategoriesHelper", 3)
    ARGENTRY("atl140", "AtlIPersistStreamInit_Load", 4)
    ARGENTRY("atl140", "AtlIPersistStreamInit_Save", 5)
    ARGENTRY("atl140", "AtlIPersistPropertyBag_Load", 5)
    ARGENTRY("atl140", "AtlIPersistPropertyBag_Save", 6)
    ARGENTRY("atl140", "AtlGetObjectSourceInterface", 5)
    ARGENTRY("atl140", "AtlLoadTypeLib", 4)
    ARGENTRY("atl140", "AtlModuleAddTermFunc", 3)
    ARGENTRY("atl140", "AtlAxCreateControlLic", 5)
    ARGENTRY("atl140", "AtlAxCreateControlLicEx", 8)
    ARGENTRY("atl140", "AtlCreateRegistrar", 1)
    ARGENTRY("atl140", "AtlCallTermFunc", 1)
    ARGENTRY("atl140", "AtlWinModuleInit", 1)
    ARGENTRY("atl140", "??0CAtlBaseModule@ATL@@QEAA@XZ", 0)
    ARGENTRY("atl140", "??0CAtlComModule@ATL@@QEAA@XZ", 0)
    ARGENTRY("atl140", "??0CAtlWinModule@ATL@@QEAA@XZ", 0)
    ARGENTRY("atl140", "??0CComModule@ATL@@QEAA@XZ", 0)
    ARGENTRY("atl140", "??1CAtlBaseModule@ATL@@QEAA@XZ", 0)
    ARGENTRY("atl140", "??1CAtlComModule@ATL@@QEAA@XZ", 0)
    ARGENTRY("atl140", "??1CAtlWinModule@ATL@@QEAA@XZ", 0)
    ARGENTRY("atl140", "??1CComModule@ATL@@QEAA@XZ", 0)
    ARGENTRY("atl140", "?GetClassObject@CComModule@ATL@@QEAAJPEBX0PEAPEAX@Z", 3)
    ARGENTRY("atl140", "?RegisterClassObjects@CComModule@ATL@@QEAAJKK@Z", 2)
    ARGENTRY("atl140", "?RegisterServer@CAtlComModule@ATL@@QEAAJHPEBX@Z", 2)
    ARGENTRY("atl140", "?RegisterServer@CComModule@ATL@@QEAAJHPEBX@Z", 2)
    ARGENTRY("atl140", "?RegisterTypeLib@CAtlComModule@ATL@@QEAAJPEB_W@Z", 1)
    ARGENTRY("atl140", "?RevokeClassObjects@CComModule@ATL@@QEAAJXZ", 0)
    ARGENTRY("atl140", "?UnregisterServer@CAtlComModule@ATL@@QEAAJHPEBX@Z", 2)
    ARGENTRY("atl140", "?UnregisterServer@CComModule@ATL@@QEAAJHPEBX@Z", 2)

    // R15 x86 spellings the mangled decoder cannot answer
    // (varargs Format, 11-arg CreateEx, ATL module classes);
    // hand entries for the whole set keep gaps at zero.
    ARGENTRY("mfc140", "??0?$CSimpleStringT@D@ATL@@QAE@ABV01@@Z", 1)
    ARGENTRY("mfc140", "??0?$CSimpleStringT@D@ATL@@QAE@PAUIAtlStringMgr@1@@Z", 1)
    ARGENTRY("mfc140", "??0?$CSimpleStringT@D@ATL@@QAE@PBDHPAUIAtlStringMgr@1@@Z", 3)
    ARGENTRY("mfc140", "??0?$CSimpleStringT@D@ATL@@QAE@PBDPAUIAtlStringMgr@1@@Z", 2)
    ARGENTRY("mfc140", "??0?$CSimpleStringT@_W@ATL@@QAE@ABV01@@Z", 1)
    ARGENTRY("mfc140", "??0?$CSimpleStringT@_W@ATL@@QAE@PAUIAtlStringMgr@1@@Z", 1)
    ARGENTRY("mfc140", "??0?$CSimpleStringT@_W@ATL@@QAE@PB_WHPAUIAtlStringMgr@1@@Z", 3)
    ARGENTRY("mfc140", "??0?$CSimpleStringT@_W@ATL@@QAE@PB_WPAUIAtlStringMgr@1@@Z", 2)
    ARGENTRY("mfc140", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAE@ABV01@@Z", 1)
    ARGENTRY("mfc140", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAE@DH@Z", 2)
    ARGENTRY("mfc140", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAE@PBDH@Z", 2)
    ARGENTRY("mfc140", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAE@PBD@Z", 1)
    ARGENTRY("mfc140", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAE@PBE@Z", 1)
    ARGENTRY("mfc140", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAE@PB_W@Z", 1)
    ARGENTRY("mfc140", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAE@ABV01@@Z", 1)
    ARGENTRY("mfc140", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAE@PBD@Z", 1)
    ARGENTRY("mfc140", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAE@PBE@Z", 1)
    ARGENTRY("mfc140", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAE@PB_WH@Z", 2)
    ARGENTRY("mfc140", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAE@PB_W@Z", 1)
    ARGENTRY("mfc140", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAE@_WH@Z", 2)
    ARGENTRY("mfc140", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??1?$CSimpleStringT@D@ATL@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??1?$CSimpleStringT@_W@ATL@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??4?$CSimpleStringT@D@ATL@@QAEAAV01@ABV01@@Z", 1)
    ARGENTRY("mfc140", "??4?$CSimpleStringT@_W@ATL@@QAEAAV01@ABV01@@Z", 1)
    ARGENTRY("mfc140", "??4?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEAAV01@ABV01@@Z", 1)
    ARGENTRY("mfc140", "??4?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEAAV01@D@Z", 1)
    ARGENTRY("mfc140", "??4?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEAAV01@PBD@Z", 1)
    ARGENTRY("mfc140", "??4?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEAAV01@PBE@Z", 1)
    ARGENTRY("mfc140", "??4?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEAAV01@PB_W@Z", 1)
    ARGENTRY("mfc140", "??4?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEAAV01@ABV01@@Z", 1)
    ARGENTRY("mfc140", "??4?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEAAV01@PBD@Z", 1)
    ARGENTRY("mfc140", "??4?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEAAV01@PBE@Z", 1)
    ARGENTRY("mfc140", "??4?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEAAV01@PB_W@Z", 1)
    ARGENTRY("mfc140", "??4?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEAAV01@_W@Z", 1)
    ARGENTRY("mfc140", "?AllocSysString@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBEPA_WXZ", 0)
    ARGENTRY("mfc140", "?AllocSysString@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBEPA_WXZ", 0)
    ARGENTRY("mfc140", "?Append@?$CSimpleStringT@D@ATL@@QAEXABV12@@Z", 1)
    ARGENTRY("mfc140", "?Append@?$CSimpleStringT@D@ATL@@QAEXPBDH@Z", 2)
    ARGENTRY("mfc140", "?Append@?$CSimpleStringT@_W@ATL@@QAEXABV12@@Z", 1)
    ARGENTRY("mfc140", "?Append@?$CSimpleStringT@_W@ATL@@QAEXPB_WH@Z", 2)
    ARGENTRY("mfc140", "?AppendChar@?$CSimpleStringT@D@ATL@@QAEXD@Z", 1)
    ARGENTRY("mfc140", "?AppendChar@?$CSimpleStringT@_W@ATL@@QAEX_W@Z", 1)
    ARGENTRY("mfc140", "?AppendFormat@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAAXPBDZZ", 1)
    ARGENTRY("mfc140", "?AppendFormat@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAAXPB_WZZ", 1)
    ARGENTRY("mfc140", "?Compare@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBEHPBD@Z", 1)
    ARGENTRY("mfc140", "?Compare@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBEHPB_W@Z", 1)
    ARGENTRY("mfc140", "?CompareNoCase@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBEHPBD@Z", 1)
    ARGENTRY("mfc140", "?CompareNoCase@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBEHPB_W@Z", 1)
    ARGENTRY("mfc140", "?Concatenate@?$CSimpleStringT@D@ATL@@SAXAAV12@PBDH1H@Z", 4)
    ARGENTRY("mfc140", "?Concatenate@?$CSimpleStringT@_W@ATL@@SAXAAV12@PB_WH1H@Z", 4)
    ARGENTRY("mfc140", "?CopyChars@?$CSimpleStringT@D@ATL@@SAXPADIPBDH@Z", 4)
    ARGENTRY("mfc140", "?CopyChars@?$CSimpleStringT@_W@ATL@@SAXPA_WIPB_WH@Z", 4)
    ARGENTRY("mfc140", "?Delete@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEHHH@Z", 2)
    ARGENTRY("mfc140", "?Delete@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEHHH@Z", 2)
    ARGENTRY("mfc140", "?Empty@?$CSimpleStringT@D@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?Empty@?$CSimpleStringT@_W@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?Find@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBEHDH@Z", 2)
    ARGENTRY("mfc140", "?Find@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBEHPBDH@Z", 2)
    ARGENTRY("mfc140", "?Find@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBEHPB_WH@Z", 2)
    ARGENTRY("mfc140", "?Find@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBEH_WH@Z", 2)
    ARGENTRY("mfc140", "?FindOneOf@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBEHPBD@Z", 1)
    ARGENTRY("mfc140", "?FindOneOf@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBEHPB_W@Z", 1)
    ARGENTRY("mfc140", "?Format@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAAXPBDZZ", 1)
    ARGENTRY("mfc140", "?Format@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAAXPB_WZZ", 1)
    ARGENTRY("mfc140", "?FormatV@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXPBDPAD@Z", 2)
    ARGENTRY("mfc140", "?FormatV@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEXPB_WPAD@Z", 2)
    ARGENTRY("mfc140", "?FreeExtra@?$CSimpleStringT@D@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?FreeExtra@?$CSimpleStringT@_W@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?GetBuffer@?$CSimpleStringT@D@ATL@@QAEPADH@Z", 1)
    ARGENTRY("mfc140", "?GetBuffer@?$CSimpleStringT@D@ATL@@QAEPADXZ", 0)
    ARGENTRY("mfc140", "?GetBuffer@?$CSimpleStringT@_W@ATL@@QAEPA_WH@Z", 1)
    ARGENTRY("mfc140", "?GetBuffer@?$CSimpleStringT@_W@ATL@@QAEPA_WXZ", 0)
    ARGENTRY("mfc140", "?GetBufferSetLength@?$CSimpleStringT@D@ATL@@QAEPADH@Z", 1)
    ARGENTRY("mfc140", "?GetBufferSetLength@?$CSimpleStringT@_W@ATL@@QAEPA_WH@Z", 1)
    ARGENTRY("mfc140", "?GetLength@?$CSimpleStringT@D@ATL@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?GetLength@?$CSimpleStringT@_W@ATL@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?GetString@?$CSimpleStringT@D@ATL@@QBEPBDXZ", 0)
    ARGENTRY("mfc140", "?GetString@?$CSimpleStringT@_W@ATL@@QBEPB_WXZ", 0)
    ARGENTRY("mfc140", "?Insert@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEHHD@Z", 2)
    ARGENTRY("mfc140", "?Insert@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEHHPBD@Z", 2)
    ARGENTRY("mfc140", "?Insert@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEHHPB_W@Z", 2)
    ARGENTRY("mfc140", "?Insert@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEHH_W@Z", 2)
    ARGENTRY("mfc140", "?IsEmpty@?$CSimpleStringT@D@ATL@@QBE_NXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@?$CSimpleStringT@_W@ATL@@QBE_NXZ", 0)
    ARGENTRY("mfc140", "?Left@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBE?AV12@H@Z", 1)
    ARGENTRY("mfc140", "?Left@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBE?AV12@H@Z", 1)
    ARGENTRY("mfc140", "?LoadString@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEHI@Z", 1)
    ARGENTRY("mfc140", "?LoadString@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEHI@Z", 1)
    ARGENTRY("mfc140", "?MakeLower@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?MakeLower@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?MakeReverse@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?MakeReverse@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?MakeUpper@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?MakeUpper@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?Mid@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBE?AV12@HH@Z", 2)
    ARGENTRY("mfc140", "?Mid@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBE?AV12@HH@Z", 2)
    ARGENTRY("mfc140", "?Preallocate@?$CSimpleStringT@D@ATL@@QAEXH@Z", 1)
    ARGENTRY("mfc140", "?Preallocate@?$CSimpleStringT@_W@ATL@@QAEXH@Z", 1)
    ARGENTRY("mfc140", "?ReleaseBuffer@?$CSimpleStringT@D@ATL@@QAEXH@Z", 1)
    ARGENTRY("mfc140", "?ReleaseBuffer@?$CSimpleStringT@_W@ATL@@QAEXH@Z", 1)
    ARGENTRY("mfc140", "?ReleaseBufferSetLength@?$CSimpleStringT@D@ATL@@QAEXH@Z", 1)
    ARGENTRY("mfc140", "?ReleaseBufferSetLength@?$CSimpleStringT@_W@ATL@@QAEXH@Z", 1)
    ARGENTRY("mfc140", "?Remove@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEHD@Z", 1)
    ARGENTRY("mfc140", "?Remove@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEH_W@Z", 1)
    ARGENTRY("mfc140", "?Replace@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEHDD@Z", 2)
    ARGENTRY("mfc140", "?Replace@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEHPBD0@Z", 2)
    ARGENTRY("mfc140", "?Replace@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEHPB_W0@Z", 2)
    ARGENTRY("mfc140", "?Replace@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEH_W0@Z", 2)
    ARGENTRY("mfc140", "?Right@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBE?AV12@H@Z", 1)
    ARGENTRY("mfc140", "?Right@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBE?AV12@H@Z", 1)
    ARGENTRY("mfc140", "?SetString@?$CSimpleStringT@D@ATL@@QAEXPBDH@Z", 2)
    ARGENTRY("mfc140", "?SetString@?$CSimpleStringT@D@ATL@@QAEXPBD@Z", 1)
    ARGENTRY("mfc140", "?SetString@?$CSimpleStringT@_W@ATL@@QAEXPB_WH@Z", 2)
    ARGENTRY("mfc140", "?SetString@?$CSimpleStringT@_W@ATL@@QAEXPB_W@Z", 1)
    ARGENTRY("mfc140", "?SetSysString@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBEXPAPA_W@Z", 1)
    ARGENTRY("mfc140", "?SetSysString@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBEXPAPA_W@Z", 1)
    ARGENTRY("mfc140", "?StringLength@?$CSimpleStringT@D@ATL@@SAHPBD@Z", 1)
    ARGENTRY("mfc140", "?StringLength@?$CSimpleStringT@_W@ATL@@SAHPB_W@Z", 1)
    ARGENTRY("mfc140", "?StringLengthN@?$CSimpleStringT@D@ATL@@SAHPBDI@Z", 2)
    ARGENTRY("mfc140", "?StringLengthN@?$CSimpleStringT@_W@ATL@@SAHPB_WI@Z", 2)
    ARGENTRY("mfc140", "?Trim@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?Trim@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?TrimLeft@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?TrimLeft@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?TrimRight@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?TrimRight@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?Truncate@?$CSimpleStringT@D@ATL@@QAEXH@Z", 1)
    ARGENTRY("mfc140", "?Truncate@?$CSimpleStringT@_W@ATL@@QAEXH@Z", 1)
    ARGENTRY("mfc140", "??Y?$CSimpleStringT@D@ATL@@QAEAAV01@ABV01@@Z", 1)
    ARGENTRY("mfc140", "??Y?$CSimpleStringT@_W@ATL@@QAEAAV01@ABV01@@Z", 1)
    ARGENTRY("mfc140", "??Y?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEAAV01@ABV01@@Z", 1)
    ARGENTRY("mfc140", "??Y?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEAAV01@D@Z", 1)
    ARGENTRY("mfc140", "??Y?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEAAV01@PBD@Z", 1)
    ARGENTRY("mfc140", "??Y?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEAAV01@ABV01@@Z", 1)
    ARGENTRY("mfc140", "??Y?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEAAV01@PB_W@Z", 1)
    ARGENTRY("mfc140", "??Y?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEAAV01@_W@Z", 1)
    ARGENTRY("mfc140", "??0CCmdTarget@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??0CDialog@@QAE@IPAVCWnd@@@Z", 2)
    ARGENTRY("mfc140", "??0CDialog@@QAE@PBDPAVCWnd@@@Z", 2)
    ARGENTRY("mfc140", "??0CObject@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??0CWinAppEx@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??0CWinApp@@QAE@PBD@Z", 1)
    ARGENTRY("mfc140", "??0CWinThread@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??0CWnd@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??1CCmdTarget@@UAE@XZ", 0)
    ARGENTRY("mfc140", "??1CDialog@@UAE@XZ", 0)
    ARGENTRY("mfc140", "??1CObject@@UAE@XZ", 0)
    ARGENTRY("mfc140", "??1CWinAppEx@@UAE@XZ", 0)
    ARGENTRY("mfc140", "??1CWinApp@@UAE@XZ", 0)
    ARGENTRY("mfc140", "??1CWinThread@@UAE@XZ", 0)
    ARGENTRY("mfc140", "??1CWnd@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?AfxGetApp@@YAPAVCWinApp@@XZ", 0)
    ARGENTRY("mfc140", "?AfxGetInstanceHandle@@YAPAUHINSTANCE__@@XZ", 0)
    ARGENTRY("mfc140", "?AfxGetResourceHandle@@YAPAUHINSTANCE__@@XZ", 0)
    ARGENTRY("mfc140", "?AfxMessageBox@@YAHPBDII@Z", 3)
    ARGENTRY("mfc140", "?AfxThrowMemoryException@@YAXXZ", 0)
    ARGENTRY("mfc140", "?AfxThrowNotSupportedException@@YAXXZ", 0)
    ARGENTRY("mfc140", "?AfxThrowResourceException@@YAXXZ", 0)
    ARGENTRY("mfc140", "?AfxWinInit@@YAHPAUHINSTANCE__@@0PADH@Z", 4)
    ARGENTRY("mfc140", "?Create@CDialog@@QAEHIPAVCWnd@@@Z", 2)
    ARGENTRY("mfc140", "?Create@CDialog@@QAEHPBDPAVCWnd@@@Z", 2)
    ARGENTRY("mfc140", "?Create@CWnd@@UAEHPBD0KABURECT@@PAV1@IPAVCCreateContext@@@Z", 7)
    ARGENTRY("mfc140", "?CreateEx@CWnd@@UAEHKPBD0KHHHHPAUHWND__@@PAUHMENU__@@PAX@Z", 11)
    ARGENTRY("mfc140", "?DestroyWindow@CWnd@@QAEHXZ", 0)
    ARGENTRY("mfc140", "?DoModal@CDialog@@UAEHXZ", 0)
    ARGENTRY("mfc140", "?EnableWindow@CWnd@@QAEXH@Z", 1)
    ARGENTRY("mfc140", "?EndDialog@CDialog@@QAEXH@Z", 1)
    ARGENTRY("mfc140", "?ExitInstance@CWinApp@@UAEHXZ", 0)
    ARGENTRY("mfc140", "?GetDlgItem@CWnd@@QBEPAV1@H@Z", 1)
    ARGENTRY("mfc140", "?GetSafeHwnd@CWnd@@QBEPAUHWND__@@XZ", 0)
    ARGENTRY("mfc140", "?GetWindowTextA@CWnd@@QBEHPADH@Z", 2)
    ARGENTRY("mfc140", "?InitInstance@CWinApp@@UAEHXZ", 0)
    ARGENTRY("mfc140", "?InitInstance@CWinThread@@UAEHXZ", 0)
    ARGENTRY("mfc140", "?IsWindowVisible@CWnd@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?MessageBoxA@CWnd@@QAEHPBD0I@Z", 3)
    ARGENTRY("mfc140", "?OnCancel@CDialog@@UAEXXZ", 0)
    ARGENTRY("mfc140", "?OnOK@CDialog@@UAEXXZ", 0)
    ARGENTRY("mfc140", "?PreCreateWindow@CWnd@@UAEHAAUtagCREATESTRUCTA@@@Z", 1)
    ARGENTRY("mfc140", "?PreCreateWindow@CWnd@@UAEHAAUtagCREATESTRUCTW@@@Z", 1)
    ARGENTRY("mfc140", "?Run@CWinApp@@UAEHXZ", 0)
    ARGENTRY("mfc140", "?Run@CWinThread@@UAEHXZ", 0)
    ARGENTRY("mfc140", "?SetWindowTextA@CWnd@@QAEXPBD@Z", 1)
    ARGENTRY("mfc140", "?ShowWindow@CWnd@@QAEHH@Z", 1)
    ARGENTRY("mfc140", "?SubclassWindow@CWnd@@QAEHPAUHWND__@@@Z", 1)
    ARGENTRY("mfc140", "?UnsubclassWindow@CWnd@@QAEPAUHWND__@@XZ", 0)
    ARGENTRY("mfc140", "?UpdateWindow@CWnd@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "??0?$CSimpleStringT@D@ATL@@QAE@ABV01@@Z", 1)
    ARGENTRY("mfc140u", "??0?$CSimpleStringT@D@ATL@@QAE@PAUIAtlStringMgr@1@@Z", 1)
    ARGENTRY("mfc140u", "??0?$CSimpleStringT@D@ATL@@QAE@PBDHPAUIAtlStringMgr@1@@Z", 3)
    ARGENTRY("mfc140u", "??0?$CSimpleStringT@D@ATL@@QAE@PBDPAUIAtlStringMgr@1@@Z", 2)
    ARGENTRY("mfc140u", "??0?$CSimpleStringT@_W@ATL@@QAE@ABV01@@Z", 1)
    ARGENTRY("mfc140u", "??0?$CSimpleStringT@_W@ATL@@QAE@PAUIAtlStringMgr@1@@Z", 1)
    ARGENTRY("mfc140u", "??0?$CSimpleStringT@_W@ATL@@QAE@PB_WHPAUIAtlStringMgr@1@@Z", 3)
    ARGENTRY("mfc140u", "??0?$CSimpleStringT@_W@ATL@@QAE@PB_WPAUIAtlStringMgr@1@@Z", 2)
    ARGENTRY("mfc140u", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAE@ABV01@@Z", 1)
    ARGENTRY("mfc140u", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAE@DH@Z", 2)
    ARGENTRY("mfc140u", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAE@PBDH@Z", 2)
    ARGENTRY("mfc140u", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAE@PBD@Z", 1)
    ARGENTRY("mfc140u", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAE@PBE@Z", 1)
    ARGENTRY("mfc140u", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAE@PB_W@Z", 1)
    ARGENTRY("mfc140u", "??0?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAE@ABV01@@Z", 1)
    ARGENTRY("mfc140u", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAE@PBD@Z", 1)
    ARGENTRY("mfc140u", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAE@PBE@Z", 1)
    ARGENTRY("mfc140u", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAE@PB_WH@Z", 2)
    ARGENTRY("mfc140u", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAE@PB_W@Z", 1)
    ARGENTRY("mfc140u", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAE@_WH@Z", 2)
    ARGENTRY("mfc140u", "??0?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??1?$CSimpleStringT@D@ATL@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??1?$CSimpleStringT@_W@ATL@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??4?$CSimpleStringT@D@ATL@@QAEAAV01@ABV01@@Z", 1)
    ARGENTRY("mfc140u", "??4?$CSimpleStringT@_W@ATL@@QAEAAV01@ABV01@@Z", 1)
    ARGENTRY("mfc140u", "??4?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEAAV01@ABV01@@Z", 1)
    ARGENTRY("mfc140u", "??4?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEAAV01@D@Z", 1)
    ARGENTRY("mfc140u", "??4?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEAAV01@PBD@Z", 1)
    ARGENTRY("mfc140u", "??4?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEAAV01@PBE@Z", 1)
    ARGENTRY("mfc140u", "??4?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEAAV01@PB_W@Z", 1)
    ARGENTRY("mfc140u", "??4?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEAAV01@ABV01@@Z", 1)
    ARGENTRY("mfc140u", "??4?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEAAV01@PBD@Z", 1)
    ARGENTRY("mfc140u", "??4?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEAAV01@PBE@Z", 1)
    ARGENTRY("mfc140u", "??4?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEAAV01@PB_W@Z", 1)
    ARGENTRY("mfc140u", "??4?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEAAV01@_W@Z", 1)
    ARGENTRY("mfc140u", "?AllocSysString@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBEPA_WXZ", 0)
    ARGENTRY("mfc140u", "?AllocSysString@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBEPA_WXZ", 0)
    ARGENTRY("mfc140u", "?Append@?$CSimpleStringT@D@ATL@@QAEXABV12@@Z", 1)
    ARGENTRY("mfc140u", "?Append@?$CSimpleStringT@D@ATL@@QAEXPBDH@Z", 2)
    ARGENTRY("mfc140u", "?Append@?$CSimpleStringT@_W@ATL@@QAEXABV12@@Z", 1)
    ARGENTRY("mfc140u", "?Append@?$CSimpleStringT@_W@ATL@@QAEXPB_WH@Z", 2)
    ARGENTRY("mfc140u", "?AppendChar@?$CSimpleStringT@D@ATL@@QAEXD@Z", 1)
    ARGENTRY("mfc140u", "?AppendChar@?$CSimpleStringT@_W@ATL@@QAEX_W@Z", 1)
    ARGENTRY("mfc140u", "?AppendFormat@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAAXPBDZZ", 1)
    ARGENTRY("mfc140u", "?AppendFormat@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAAXPB_WZZ", 1)
    ARGENTRY("mfc140u", "?Compare@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBEHPBD@Z", 1)
    ARGENTRY("mfc140u", "?Compare@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBEHPB_W@Z", 1)
    ARGENTRY("mfc140u", "?CompareNoCase@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBEHPBD@Z", 1)
    ARGENTRY("mfc140u", "?CompareNoCase@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBEHPB_W@Z", 1)
    ARGENTRY("mfc140u", "?Concatenate@?$CSimpleStringT@D@ATL@@SAXAAV12@PBDH1H@Z", 4)
    ARGENTRY("mfc140u", "?Concatenate@?$CSimpleStringT@_W@ATL@@SAXAAV12@PB_WH1H@Z", 4)
    ARGENTRY("mfc140u", "?CopyChars@?$CSimpleStringT@D@ATL@@SAXPADIPBDH@Z", 4)
    ARGENTRY("mfc140u", "?CopyChars@?$CSimpleStringT@_W@ATL@@SAXPA_WIPB_WH@Z", 4)
    ARGENTRY("mfc140u", "?Delete@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEHHH@Z", 2)
    ARGENTRY("mfc140u", "?Delete@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEHHH@Z", 2)
    ARGENTRY("mfc140u", "?Empty@?$CSimpleStringT@D@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?Empty@?$CSimpleStringT@_W@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?Find@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBEHDH@Z", 2)
    ARGENTRY("mfc140u", "?Find@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBEHPBDH@Z", 2)
    ARGENTRY("mfc140u", "?Find@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBEHPB_WH@Z", 2)
    ARGENTRY("mfc140u", "?Find@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBEH_WH@Z", 2)
    ARGENTRY("mfc140u", "?FindOneOf@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBEHPBD@Z", 1)
    ARGENTRY("mfc140u", "?FindOneOf@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBEHPB_W@Z", 1)
    ARGENTRY("mfc140u", "?Format@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAAXPBDZZ", 1)
    ARGENTRY("mfc140u", "?Format@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAAXPB_WZZ", 1)
    ARGENTRY("mfc140u", "?FormatV@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXPBDPAD@Z", 2)
    ARGENTRY("mfc140u", "?FormatV@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEXPB_WPAD@Z", 2)
    ARGENTRY("mfc140u", "?FreeExtra@?$CSimpleStringT@D@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?FreeExtra@?$CSimpleStringT@_W@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?GetBuffer@?$CSimpleStringT@D@ATL@@QAEPADH@Z", 1)
    ARGENTRY("mfc140u", "?GetBuffer@?$CSimpleStringT@D@ATL@@QAEPADXZ", 0)
    ARGENTRY("mfc140u", "?GetBuffer@?$CSimpleStringT@_W@ATL@@QAEPA_WH@Z", 1)
    ARGENTRY("mfc140u", "?GetBuffer@?$CSimpleStringT@_W@ATL@@QAEPA_WXZ", 0)
    ARGENTRY("mfc140u", "?GetBufferSetLength@?$CSimpleStringT@D@ATL@@QAEPADH@Z", 1)
    ARGENTRY("mfc140u", "?GetBufferSetLength@?$CSimpleStringT@_W@ATL@@QAEPA_WH@Z", 1)
    ARGENTRY("mfc140u", "?GetLength@?$CSimpleStringT@D@ATL@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?GetLength@?$CSimpleStringT@_W@ATL@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?GetString@?$CSimpleStringT@D@ATL@@QBEPBDXZ", 0)
    ARGENTRY("mfc140u", "?GetString@?$CSimpleStringT@_W@ATL@@QBEPB_WXZ", 0)
    ARGENTRY("mfc140u", "?Insert@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEHHD@Z", 2)
    ARGENTRY("mfc140u", "?Insert@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEHHPBD@Z", 2)
    ARGENTRY("mfc140u", "?Insert@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEHHPB_W@Z", 2)
    ARGENTRY("mfc140u", "?Insert@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEHH_W@Z", 2)
    ARGENTRY("mfc140u", "?IsEmpty@?$CSimpleStringT@D@ATL@@QBE_NXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@?$CSimpleStringT@_W@ATL@@QBE_NXZ", 0)
    ARGENTRY("mfc140u", "?Left@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBE?AV12@H@Z", 1)
    ARGENTRY("mfc140u", "?Left@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBE?AV12@H@Z", 1)
    ARGENTRY("mfc140u", "?LoadString@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEHI@Z", 1)
    ARGENTRY("mfc140u", "?LoadString@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEHI@Z", 1)
    ARGENTRY("mfc140u", "?MakeLower@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?MakeLower@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?MakeReverse@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?MakeReverse@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?MakeUpper@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?MakeUpper@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?Mid@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBE?AV12@HH@Z", 2)
    ARGENTRY("mfc140u", "?Mid@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBE?AV12@HH@Z", 2)
    ARGENTRY("mfc140u", "?Preallocate@?$CSimpleStringT@D@ATL@@QAEXH@Z", 1)
    ARGENTRY("mfc140u", "?Preallocate@?$CSimpleStringT@_W@ATL@@QAEXH@Z", 1)
    ARGENTRY("mfc140u", "?ReleaseBuffer@?$CSimpleStringT@D@ATL@@QAEXH@Z", 1)
    ARGENTRY("mfc140u", "?ReleaseBuffer@?$CSimpleStringT@_W@ATL@@QAEXH@Z", 1)
    ARGENTRY("mfc140u", "?ReleaseBufferSetLength@?$CSimpleStringT@D@ATL@@QAEXH@Z", 1)
    ARGENTRY("mfc140u", "?ReleaseBufferSetLength@?$CSimpleStringT@_W@ATL@@QAEXH@Z", 1)
    ARGENTRY("mfc140u", "?Remove@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEHD@Z", 1)
    ARGENTRY("mfc140u", "?Remove@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEH_W@Z", 1)
    ARGENTRY("mfc140u", "?Replace@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEHDD@Z", 2)
    ARGENTRY("mfc140u", "?Replace@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEHPBD0@Z", 2)
    ARGENTRY("mfc140u", "?Replace@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEHPB_W0@Z", 2)
    ARGENTRY("mfc140u", "?Replace@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEH_W0@Z", 2)
    ARGENTRY("mfc140u", "?Right@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBE?AV12@H@Z", 1)
    ARGENTRY("mfc140u", "?Right@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBE?AV12@H@Z", 1)
    ARGENTRY("mfc140u", "?SetString@?$CSimpleStringT@D@ATL@@QAEXPBDH@Z", 2)
    ARGENTRY("mfc140u", "?SetString@?$CSimpleStringT@D@ATL@@QAEXPBD@Z", 1)
    ARGENTRY("mfc140u", "?SetString@?$CSimpleStringT@_W@ATL@@QAEXPB_WH@Z", 2)
    ARGENTRY("mfc140u", "?SetString@?$CSimpleStringT@_W@ATL@@QAEXPB_W@Z", 1)
    ARGENTRY("mfc140u", "?SetSysString@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBEXPAPA_W@Z", 1)
    ARGENTRY("mfc140u", "?SetSysString@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBEXPAPA_W@Z", 1)
    ARGENTRY("mfc140u", "?StringLength@?$CSimpleStringT@D@ATL@@SAHPBD@Z", 1)
    ARGENTRY("mfc140u", "?StringLength@?$CSimpleStringT@_W@ATL@@SAHPB_W@Z", 1)
    ARGENTRY("mfc140u", "?StringLengthN@?$CSimpleStringT@D@ATL@@SAHPBDI@Z", 2)
    ARGENTRY("mfc140u", "?StringLengthN@?$CSimpleStringT@_W@ATL@@SAHPB_WI@Z", 2)
    ARGENTRY("mfc140u", "?Trim@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?Trim@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?TrimLeft@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?TrimLeft@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?TrimRight@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?TrimRight@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?Truncate@?$CSimpleStringT@D@ATL@@QAEXH@Z", 1)
    ARGENTRY("mfc140u", "?Truncate@?$CSimpleStringT@_W@ATL@@QAEXH@Z", 1)
    ARGENTRY("mfc140u", "??Y?$CSimpleStringT@D@ATL@@QAEAAV01@ABV01@@Z", 1)
    ARGENTRY("mfc140u", "??Y?$CSimpleStringT@_W@ATL@@QAEAAV01@ABV01@@Z", 1)
    ARGENTRY("mfc140u", "??Y?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEAAV01@ABV01@@Z", 1)
    ARGENTRY("mfc140u", "??Y?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEAAV01@D@Z", 1)
    ARGENTRY("mfc140u", "??Y?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEAAV01@PBD@Z", 1)
    ARGENTRY("mfc140u", "??Y?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEAAV01@ABV01@@Z", 1)
    ARGENTRY("mfc140u", "??Y?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEAAV01@PB_W@Z", 1)
    ARGENTRY("mfc140u", "??Y?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEAAV01@_W@Z", 1)
    ARGENTRY("mfc140u", "??0CCmdTarget@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??0CDialog@@QAE@IPAVCWnd@@@Z", 2)
    ARGENTRY("mfc140u", "??0CDialog@@QAE@PB_WPAVCWnd@@@Z", 2)
    ARGENTRY("mfc140u", "??0CObject@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??0CWinAppEx@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??0CWinApp@@QAE@PB_W@Z", 1)
    ARGENTRY("mfc140u", "??0CWinThread@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??0CWnd@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CCmdTarget@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CDialog@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CObject@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CWinAppEx@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CWinApp@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CWinThread@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CWnd@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "?AfxGetApp@@YAPAVCWinApp@@XZ", 0)
    ARGENTRY("mfc140u", "?AfxGetInstanceHandle@@YAPAUHINSTANCE__@@XZ", 0)
    ARGENTRY("mfc140u", "?AfxGetResourceHandle@@YAPAUHINSTANCE__@@XZ", 0)
    ARGENTRY("mfc140u", "?AfxMessageBox@@YAHPB_WII@Z", 3)
    ARGENTRY("mfc140u", "?AfxThrowMemoryException@@YAXXZ", 0)
    ARGENTRY("mfc140u", "?AfxThrowNotSupportedException@@YAXXZ", 0)
    ARGENTRY("mfc140u", "?AfxThrowResourceException@@YAXXZ", 0)
    ARGENTRY("mfc140u", "?AfxWinInit@@YAHPAUHINSTANCE__@@0PA_WH@Z", 4)
    ARGENTRY("mfc140u", "?Create@CDialog@@QAEHIPAVCWnd@@@Z", 2)
    ARGENTRY("mfc140u", "?Create@CDialog@@QAEHPB_WPAVCWnd@@@Z", 2)
    ARGENTRY("mfc140u", "?Create@CWnd@@UAEHPB_W0KABURECT@@PAV1@IPAVCCreateContext@@@Z", 7)
    ARGENTRY("mfc140u", "?CreateEx@CWnd@@UAEHKPB_W0KHHHHPAUHWND__@@PAUHMENU__@@PAX@Z", 11)
    ARGENTRY("mfc140u", "?DestroyWindow@CWnd@@QAEHXZ", 0)
    ARGENTRY("mfc140u", "?DoModal@CDialog@@UAEHXZ", 0)
    ARGENTRY("mfc140u", "?EnableWindow@CWnd@@QAEXH@Z", 1)
    ARGENTRY("mfc140u", "?EndDialog@CDialog@@QAEXH@Z", 1)
    ARGENTRY("mfc140u", "?ExitInstance@CWinApp@@UAEHXZ", 0)
    ARGENTRY("mfc140u", "?GetDlgItem@CWnd@@QBEPAV1@H@Z", 1)
    ARGENTRY("mfc140u", "?GetSafeHwnd@CWnd@@QBEPAUHWND__@@XZ", 0)
    ARGENTRY("mfc140u", "?GetWindowTextW@CWnd@@QBEHPA_WH@Z", 2)
    ARGENTRY("mfc140u", "?InitInstance@CWinApp@@UAEHXZ", 0)
    ARGENTRY("mfc140u", "?InitInstance@CWinThread@@UAEHXZ", 0)
    ARGENTRY("mfc140u", "?IsWindowVisible@CWnd@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?MessageBoxW@CWnd@@QAEHPB_W0I@Z", 3)
    ARGENTRY("mfc140u", "?OnCancel@CDialog@@UAEXXZ", 0)
    ARGENTRY("mfc140u", "?OnOK@CDialog@@UAEXXZ", 0)
    ARGENTRY("mfc140u", "?PreCreateWindow@CWnd@@UAEHAAUtagCREATESTRUCTA@@@Z", 1)
    ARGENTRY("mfc140u", "?PreCreateWindow@CWnd@@UAEHAAUtagCREATESTRUCTW@@@Z", 1)
    ARGENTRY("mfc140u", "?Run@CWinApp@@UAEHXZ", 0)
    ARGENTRY("mfc140u", "?Run@CWinThread@@UAEHXZ", 0)
    ARGENTRY("mfc140u", "?SetWindowTextW@CWnd@@QAEXPB_W@Z", 1)
    ARGENTRY("mfc140u", "?ShowWindow@CWnd@@QAEHH@Z", 1)
    ARGENTRY("mfc140u", "?SubclassWindow@CWnd@@QAEHPAUHWND__@@@Z", 1)
    ARGENTRY("mfc140u", "?UnsubclassWindow@CWnd@@QAEPAUHWND__@@XZ", 0)
    ARGENTRY("mfc140u", "?UpdateWindow@CWnd@@QAEXXZ", 0)
    ARGENTRY("atl140", "??0CAtlBaseModule@ATL@@QAE@XZ", 0)
    ARGENTRY("atl140", "??0CAtlComModule@ATL@@QAE@XZ", 0)
    ARGENTRY("atl140", "??0CAtlWinModule@ATL@@QAE@XZ", 0)
    ARGENTRY("atl140", "??0CComModule@ATL@@QAE@XZ", 0)
    ARGENTRY("atl140", "??1CAtlBaseModule@ATL@@QAE@XZ", 0)
    ARGENTRY("atl140", "??1CAtlComModule@ATL@@QAE@XZ", 0)
    ARGENTRY("atl140", "??1CAtlWinModule@ATL@@QAE@XZ", 0)
    ARGENTRY("atl140", "??1CComModule@ATL@@QAE@XZ", 0)
    ARGENTRY("atl140", "?GetClassObject@CComModule@ATL@@QAEJPBX0PAPAX@Z", 3)
    ARGENTRY("atl140", "?RegisterClassObjects@CComModule@ATL@@QAEJKK@Z", 2)
    ARGENTRY("atl140", "?RegisterServer@CAtlComModule@ATL@@QAEJHPBX@Z", 2)
    ARGENTRY("atl140", "?RegisterServer@CComModule@ATL@@QAEJHPBX@Z", 2)
    ARGENTRY("atl140", "?RegisterTypeLib@CAtlComModule@ATL@@QAEJPB_W@Z", 1)
    ARGENTRY("atl140", "?RevokeClassObjects@CComModule@ATL@@QAEJXZ", 0)
    ARGENTRY("atl140", "?UnregisterServer@CAtlComModule@ATL@@QAEJHPBX@Z", 2)
    ARGENTRY("atl140", "?UnregisterServer@CComModule@ATL@@QAEJHPBX@Z", 2)
    // MFC remainder slice 2 ARGENTRY (generated from the
    // same declarations as bridge_mfc_tables.inc rows)
    ARGENTRY("mfc140", "?Tokenize@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBA?AV12@PEBDAEAH@Z", 2)
    ARGENTRY("mfc140", "?Tokenize@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBE?AV12@PBDAAH@Z", 2)
    ARGENTRY("mfc140u", "?Tokenize@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBA?AV12@PEBDAEAH@Z", 2)
    ARGENTRY("mfc140u", "?Tokenize@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBE?AV12@PBDAAH@Z", 2)
    ARGENTRY("mfc140", "?Tokenize@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBA?AV12@PEB_WAEAH@Z", 2)
    ARGENTRY("mfc140", "?Tokenize@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBE?AV12@PB_WAAH@Z", 2)
    ARGENTRY("mfc140u", "?Tokenize@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBA?AV12@PEB_WAEAH@Z", 2)
    ARGENTRY("mfc140u", "?Tokenize@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBE?AV12@PB_WAAH@Z", 2)
    ARGENTRY("mfc140", "?SpanIncluding@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBA?AV12@PEBD@Z", 1)
    ARGENTRY("mfc140", "?SpanIncluding@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBE?AV12@PBD@Z", 1)
    ARGENTRY("mfc140u", "?SpanIncluding@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBA?AV12@PEBD@Z", 1)
    ARGENTRY("mfc140u", "?SpanIncluding@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBE?AV12@PBD@Z", 1)
    ARGENTRY("mfc140", "?SpanIncluding@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBA?AV12@PEB_W@Z", 1)
    ARGENTRY("mfc140", "?SpanIncluding@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBE?AV12@PB_W@Z", 1)
    ARGENTRY("mfc140u", "?SpanIncluding@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBA?AV12@PEB_W@Z", 1)
    ARGENTRY("mfc140u", "?SpanIncluding@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBE?AV12@PB_W@Z", 1)
    ARGENTRY("mfc140", "?SpanExcluding@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBA?AV12@PEBD@Z", 1)
    ARGENTRY("mfc140", "?SpanExcluding@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBE?AV12@PBD@Z", 1)
    ARGENTRY("mfc140u", "?SpanExcluding@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBA?AV12@PEBD@Z", 1)
    ARGENTRY("mfc140u", "?SpanExcluding@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBE?AV12@PBD@Z", 1)
    ARGENTRY("mfc140", "?SpanExcluding@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBA?AV12@PEB_W@Z", 1)
    ARGENTRY("mfc140", "?SpanExcluding@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBE?AV12@PB_W@Z", 1)
    ARGENTRY("mfc140u", "?SpanExcluding@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBA?AV12@PEB_W@Z", 1)
    ARGENTRY("mfc140u", "?SpanExcluding@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBE?AV12@PB_W@Z", 1)
    ARGENTRY("mfc140", "?Collate@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBAHPEBD@Z", 1)
    ARGENTRY("mfc140", "?Collate@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBEHPBD@Z", 1)
    ARGENTRY("mfc140u", "?Collate@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBAHPEBD@Z", 1)
    ARGENTRY("mfc140u", "?Collate@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBEHPBD@Z", 1)
    ARGENTRY("mfc140", "?Collate@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBAHPEB_W@Z", 1)
    ARGENTRY("mfc140", "?Collate@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBEHPB_W@Z", 1)
    ARGENTRY("mfc140u", "?Collate@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBAHPEB_W@Z", 1)
    ARGENTRY("mfc140u", "?Collate@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBEHPB_W@Z", 1)
    ARGENTRY("mfc140", "?CollateNoCase@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBAHPEBD@Z", 1)
    ARGENTRY("mfc140", "?CollateNoCase@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBEHPBD@Z", 1)
    ARGENTRY("mfc140u", "?CollateNoCase@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBAHPEBD@Z", 1)
    ARGENTRY("mfc140u", "?CollateNoCase@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBEHPBD@Z", 1)
    ARGENTRY("mfc140", "?CollateNoCase@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBAHPEB_W@Z", 1)
    ARGENTRY("mfc140", "?CollateNoCase@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBEHPB_W@Z", 1)
    ARGENTRY("mfc140u", "?CollateNoCase@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBAHPEB_W@Z", 1)
    ARGENTRY("mfc140u", "?CollateNoCase@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBEHPB_W@Z", 1)
    ARGENTRY("mfc140", "?ReverseFind@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBAHD@Z", 1)
    ARGENTRY("mfc140", "?ReverseFind@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBEHD@Z", 1)
    ARGENTRY("mfc140u", "?ReverseFind@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBAHD@Z", 1)
    ARGENTRY("mfc140u", "?ReverseFind@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBEHD@Z", 1)
    ARGENTRY("mfc140", "?ReverseFind@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBAH_W@Z", 1)
    ARGENTRY("mfc140", "?ReverseFind@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBEH_W@Z", 1)
    ARGENTRY("mfc140u", "?ReverseFind@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBAH_W@Z", 1)
    ARGENTRY("mfc140u", "?ReverseFind@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBEH_W@Z", 1)
    ARGENTRY("mfc140", "?Trim@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXD@Z", 1)
    ARGENTRY("mfc140", "?Trim@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXD@Z", 1)
    ARGENTRY("mfc140u", "?Trim@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXD@Z", 1)
    ARGENTRY("mfc140u", "?Trim@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXD@Z", 1)
    ARGENTRY("mfc140", "?Trim@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAX_W@Z", 1)
    ARGENTRY("mfc140", "?Trim@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEX_W@Z", 1)
    ARGENTRY("mfc140u", "?Trim@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAX_W@Z", 1)
    ARGENTRY("mfc140u", "?Trim@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEX_W@Z", 1)
    ARGENTRY("mfc140", "?Trim@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXPEBD@Z", 1)
    ARGENTRY("mfc140", "?Trim@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXPBD@Z", 1)
    ARGENTRY("mfc140u", "?Trim@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXPEBD@Z", 1)
    ARGENTRY("mfc140u", "?Trim@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXPBD@Z", 1)
    ARGENTRY("mfc140", "?Trim@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAXPEB_W@Z", 1)
    ARGENTRY("mfc140", "?Trim@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEXPB_W@Z", 1)
    ARGENTRY("mfc140u", "?Trim@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAXPEB_W@Z", 1)
    ARGENTRY("mfc140u", "?Trim@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEXPB_W@Z", 1)
    ARGENTRY("mfc140", "?TrimLeft@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXD@Z", 1)
    ARGENTRY("mfc140", "?TrimLeft@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXD@Z", 1)
    ARGENTRY("mfc140u", "?TrimLeft@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXD@Z", 1)
    ARGENTRY("mfc140u", "?TrimLeft@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXD@Z", 1)
    ARGENTRY("mfc140", "?TrimLeft@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAX_W@Z", 1)
    ARGENTRY("mfc140", "?TrimLeft@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEX_W@Z", 1)
    ARGENTRY("mfc140u", "?TrimLeft@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAX_W@Z", 1)
    ARGENTRY("mfc140u", "?TrimLeft@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEX_W@Z", 1)
    ARGENTRY("mfc140", "?TrimLeft@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXPEBD@Z", 1)
    ARGENTRY("mfc140", "?TrimLeft@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXPBD@Z", 1)
    ARGENTRY("mfc140u", "?TrimLeft@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXPEBD@Z", 1)
    ARGENTRY("mfc140u", "?TrimLeft@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXPBD@Z", 1)
    ARGENTRY("mfc140", "?TrimLeft@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAXPEB_W@Z", 1)
    ARGENTRY("mfc140", "?TrimLeft@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEXPB_W@Z", 1)
    ARGENTRY("mfc140u", "?TrimLeft@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAXPEB_W@Z", 1)
    ARGENTRY("mfc140u", "?TrimLeft@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEXPB_W@Z", 1)
    ARGENTRY("mfc140", "?TrimRight@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXD@Z", 1)
    ARGENTRY("mfc140", "?TrimRight@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXD@Z", 1)
    ARGENTRY("mfc140u", "?TrimRight@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXD@Z", 1)
    ARGENTRY("mfc140u", "?TrimRight@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXD@Z", 1)
    ARGENTRY("mfc140", "?TrimRight@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAX_W@Z", 1)
    ARGENTRY("mfc140", "?TrimRight@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEX_W@Z", 1)
    ARGENTRY("mfc140u", "?TrimRight@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAX_W@Z", 1)
    ARGENTRY("mfc140u", "?TrimRight@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEX_W@Z", 1)
    ARGENTRY("mfc140", "?TrimRight@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXPEBD@Z", 1)
    ARGENTRY("mfc140", "?TrimRight@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXPBD@Z", 1)
    ARGENTRY("mfc140u", "?TrimRight@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXPEBD@Z", 1)
    ARGENTRY("mfc140u", "?TrimRight@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXPBD@Z", 1)
    ARGENTRY("mfc140", "?TrimRight@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAXPEB_W@Z", 1)
    ARGENTRY("mfc140", "?TrimRight@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEXPB_W@Z", 1)
    ARGENTRY("mfc140u", "?TrimRight@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAXPEB_W@Z", 1)
    ARGENTRY("mfc140u", "?TrimRight@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEXPB_W@Z", 1)
    ARGENTRY("mfc140", "?GetAt@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBADH@Z", 1)
    ARGENTRY("mfc140", "?GetAt@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBEDH@Z", 1)
    ARGENTRY("mfc140u", "?GetAt@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBADH@Z", 1)
    ARGENTRY("mfc140u", "?GetAt@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBEDH@Z", 1)
    ARGENTRY("mfc140", "?GetAt@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBA_WH@Z", 1)
    ARGENTRY("mfc140", "?GetAt@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBE_WH@Z", 1)
    ARGENTRY("mfc140u", "?GetAt@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBA_WH@Z", 1)
    ARGENTRY("mfc140u", "?GetAt@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBE_WH@Z", 1)
    ARGENTRY("mfc140", "?SetAt@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXHD@Z", 2)
    ARGENTRY("mfc140", "?SetAt@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXHD@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEAAXHD@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QAEXHD@Z", 2)
    ARGENTRY("mfc140", "?SetAt@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAXH_W@Z", 2)
    ARGENTRY("mfc140", "?SetAt@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEXH_W@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEAAXH_W@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QAEXH_W@Z", 2)
    ARGENTRY("mfc140", "??A?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBADH@Z", 1)
    ARGENTRY("mfc140", "??A?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBEDH@Z", 1)
    ARGENTRY("mfc140u", "??A?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QEBADH@Z", 1)
    ARGENTRY("mfc140u", "??A?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@QBEDH@Z", 1)
    ARGENTRY("mfc140", "??A?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBA_WH@Z", 1)
    ARGENTRY("mfc140", "??A?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBE_WH@Z", 1)
    ARGENTRY("mfc140u", "??A?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QEBA_WH@Z", 1)
    ARGENTRY("mfc140u", "??A?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@QBE_WH@Z", 1)
    ARGENTRY("mfc140", "?Serialize@CObject@@UEAAXAEAVCArchive@@@Z", 1)
    ARGENTRY("mfc140", "?Serialize@CObject@@UAEXAAVCArchive@@@Z", 1)
    ARGENTRY("mfc140u", "?Serialize@CObject@@UEAAXAEAVCArchive@@@Z", 1)
    ARGENTRY("mfc140u", "?Serialize@CObject@@UAEXAAVCArchive@@@Z", 1)
    ARGENTRY("mfc140", "?AssertValid@CObject@@UEBAXXZ", 0)
    ARGENTRY("mfc140", "?AssertValid@CObject@@UBEXXZ", 0)
    ARGENTRY("mfc140u", "?AssertValid@CObject@@UEBAXXZ", 0)
    ARGENTRY("mfc140u", "?AssertValid@CObject@@UBEXXZ", 0)
    ARGENTRY("mfc140", "?Dump@CObject@@UEBAXPEAX@Z", 1)
    ARGENTRY("mfc140", "?Dump@CObject@@UBEXPAX@Z", 1)
    ARGENTRY("mfc140u", "?Dump@CObject@@UEBAXPEAX@Z", 1)
    ARGENTRY("mfc140u", "?Dump@CObject@@UBEXPAX@Z", 1)
    ARGENTRY("mfc140", "?GetRuntimeClass@CObject@@UEBAPEAUCRuntimeClass@@XZ", 0)
    ARGENTRY("mfc140", "?GetRuntimeClass@CObject@@UBEPAUCRuntimeClass@@XZ", 0)
    ARGENTRY("mfc140u", "?GetRuntimeClass@CObject@@UEBAPEAUCRuntimeClass@@XZ", 0)
    ARGENTRY("mfc140u", "?GetRuntimeClass@CObject@@UBEPAUCRuntimeClass@@XZ", 0)
    ARGENTRY("mfc140", "?IsKindOf@CObject@@QEBAHPEBUCRuntimeClass@@@Z", 1)
    ARGENTRY("mfc140", "?IsKindOf@CObject@@QBEHPBUCRuntimeClass@@@Z", 1)
    ARGENTRY("mfc140u", "?IsKindOf@CObject@@QEBAHPEBUCRuntimeClass@@@Z", 1)
    ARGENTRY("mfc140u", "?IsKindOf@CObject@@QBEHPBUCRuntimeClass@@@Z", 1)
    ARGENTRY("mfc140", "?IsSerializable@CObject@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?IsSerializable@CObject@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?IsSerializable@CObject@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?IsSerializable@CObject@@QBEHXZ", 0)
    ARGENTRY("mfc140", "??2CObject@@SAPEAX_K@Z", 1)
    ARGENTRY("mfc140", "??2CObject@@SAPAXI@Z", 1)
    ARGENTRY("mfc140u", "??2CObject@@SAPEAX_K@Z", 1)
    ARGENTRY("mfc140u", "??2CObject@@SAPAXI@Z", 1)
    ARGENTRY("mfc140", "??3CObject@@SAXPEAX@Z", 1)
    ARGENTRY("mfc140", "??3CObject@@SAXPAX@Z", 1)
    ARGENTRY("mfc140u", "??3CObject@@SAXPEAX@Z", 1)
    ARGENTRY("mfc140u", "??3CObject@@SAXPAX@Z", 1)
    ARGENTRY("mfc140", "?CreateObject@CRuntimeClass@@QEAAPEAVCObject@@XZ", 0)
    ARGENTRY("mfc140", "?CreateObject@CRuntimeClass@@QAEPAVCObject@@XZ", 0)
    ARGENTRY("mfc140u", "?CreateObject@CRuntimeClass@@QEAAPEAVCObject@@XZ", 0)
    ARGENTRY("mfc140u", "?CreateObject@CRuntimeClass@@QAEPAVCObject@@XZ", 0)
    ARGENTRY("mfc140", "?IsDerivedFrom@CRuntimeClass@@QEBAHPEBU1@@Z", 1)
    ARGENTRY("mfc140", "?IsDerivedFrom@CRuntimeClass@@QBEHPBU1@@Z", 1)
    ARGENTRY("mfc140u", "?IsDerivedFrom@CRuntimeClass@@QEBAHPEBU1@@Z", 1)
    ARGENTRY("mfc140u", "?IsDerivedFrom@CRuntimeClass@@QBEHPBU1@@Z", 1)
    ARGENTRY("mfc140", "??0CPoint@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??0CPoint@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??0CPoint@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??0CPoint@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??0CPoint@@QEAA@HH@Z", 2)
    ARGENTRY("mfc140", "??0CPoint@@QAE@HH@Z", 2)
    ARGENTRY("mfc140u", "??0CPoint@@QEAA@HH@Z", 2)
    ARGENTRY("mfc140u", "??0CPoint@@QAE@HH@Z", 2)
    ARGENTRY("mfc140", "??0CPoint@@QEAA@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??0CPoint@@QAE@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??0CPoint@@QEAA@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??0CPoint@@QAE@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??0CPoint@@QEAA@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??0CPoint@@QAE@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??0CPoint@@QEAA@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??0CPoint@@QAE@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "?Offset@CPoint@@QEAAXHH@Z", 2)
    ARGENTRY("mfc140", "?Offset@CPoint@@QAEXHH@Z", 2)
    ARGENTRY("mfc140u", "?Offset@CPoint@@QEAAXHH@Z", 2)
    ARGENTRY("mfc140u", "?Offset@CPoint@@QAEXHH@Z", 2)
    ARGENTRY("mfc140", "?Offset@CPoint@@QEAAXUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "?Offset@CPoint@@QAEXUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "?Offset@CPoint@@QEAAXUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "?Offset@CPoint@@QAEXUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "?Offset@CPoint@@QEAAXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "?Offset@CPoint@@QAEXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "?Offset@CPoint@@QEAAXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "?Offset@CPoint@@QAEXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??8CPoint@@QEBAHUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??8CPoint@@QBEHUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??8CPoint@@QEBAHUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??8CPoint@@QBEHUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??9CPoint@@QEBAHUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??9CPoint@@QBEHUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??9CPoint@@QEBAHUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??9CPoint@@QBEHUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??YCPoint@@QEAAXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??YCPoint@@QAEXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??YCPoint@@QEAAXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??YCPoint@@QAEXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??YCPoint@@QEAAXUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??YCPoint@@QAEXUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??YCPoint@@QEAAXUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??YCPoint@@QAEXUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??ZCPoint@@QEAAXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??ZCPoint@@QAEXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??ZCPoint@@QEAAXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??ZCPoint@@QAEXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??ZCPoint@@QEAAXUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??ZCPoint@@QAEXUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??ZCPoint@@QEAAXUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??ZCPoint@@QAEXUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??HCPoint@@QEBA?AV0@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??HCPoint@@QBE?AV0@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??HCPoint@@QEBA?AV0@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??HCPoint@@QBE?AV0@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??GCPoint@@QEBA?AV0@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??GCPoint@@QBE?AV0@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??GCPoint@@QEBA?AV0@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??GCPoint@@QBE?AV0@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??HCPoint@@QEBA?AV0@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??HCPoint@@QBE?AV0@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??HCPoint@@QEBA?AV0@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??HCPoint@@QBE?AV0@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??GCPoint@@QEBA?AVCSize@@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??GCPoint@@QBE?AVCSize@@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??GCPoint@@QEBA?AVCSize@@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??GCPoint@@QBE?AVCSize@@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??GCPoint@@QEBA?AV0@XZ", 0)
    ARGENTRY("mfc140", "??GCPoint@@QBE?AV0@XZ", 0)
    ARGENTRY("mfc140u", "??GCPoint@@QEBA?AV0@XZ", 0)
    ARGENTRY("mfc140u", "??GCPoint@@QBE?AV0@XZ", 0)
    ARGENTRY("mfc140", "??0CSize@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??0CSize@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??0CSize@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??0CSize@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??0CSize@@QEAA@HH@Z", 2)
    ARGENTRY("mfc140", "??0CSize@@QAE@HH@Z", 2)
    ARGENTRY("mfc140u", "??0CSize@@QEAA@HH@Z", 2)
    ARGENTRY("mfc140u", "??0CSize@@QAE@HH@Z", 2)
    ARGENTRY("mfc140", "??0CSize@@QEAA@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??0CSize@@QAE@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??0CSize@@QEAA@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??0CSize@@QAE@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??0CSize@@QEAA@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??0CSize@@QAE@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??0CSize@@QEAA@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??0CSize@@QAE@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??8CSize@@QEBAHUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??8CSize@@QBEHUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??8CSize@@QEBAHUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??8CSize@@QBEHUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??9CSize@@QEBAHUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??9CSize@@QBEHUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??9CSize@@QEBAHUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??9CSize@@QBEHUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??YCSize@@QEAAXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??YCSize@@QAEXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??YCSize@@QEAAXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??YCSize@@QAEXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??ZCSize@@QEAAXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??ZCSize@@QAEXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??ZCSize@@QEAAXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??ZCSize@@QAEXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??HCSize@@QEBA?AV0@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??HCSize@@QBE?AV0@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??HCSize@@QEBA?AV0@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??HCSize@@QBE?AV0@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??GCSize@@QEBA?AV0@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??GCSize@@QBE?AV0@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??GCSize@@QEBA?AV0@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??GCSize@@QBE?AV0@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??GCSize@@QEBA?AV0@XZ", 0)
    ARGENTRY("mfc140", "??GCSize@@QBE?AV0@XZ", 0)
    ARGENTRY("mfc140u", "??GCSize@@QEBA?AV0@XZ", 0)
    ARGENTRY("mfc140u", "??GCSize@@QBE?AV0@XZ", 0)
    ARGENTRY("mfc140", "??HCSize@@QEBA?AVCPoint@@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??HCSize@@QBE?AVCPoint@@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??HCSize@@QEBA?AVCPoint@@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??HCSize@@QBE?AVCPoint@@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??GCSize@@QEBA?AVCPoint@@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??GCSize@@QBE?AVCPoint@@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??GCSize@@QEBA?AVCPoint@@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??GCSize@@QBE?AVCPoint@@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??0CRect@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??0CRect@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??0CRect@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??0CRect@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??0CRect@@QEAA@HHHH@Z", 4)
    ARGENTRY("mfc140", "??0CRect@@QAE@HHHH@Z", 4)
    ARGENTRY("mfc140u", "??0CRect@@QEAA@HHHH@Z", 4)
    ARGENTRY("mfc140u", "??0CRect@@QAE@HHHH@Z", 4)
    ARGENTRY("mfc140", "??0CRect@@QEAA@AEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "??0CRect@@QAE@ABUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "??0CRect@@QEAA@AEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "??0CRect@@QAE@ABUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "??0CRect@@QEAA@UtagPOINT@@UtagSIZE@@@Z", 2)
    ARGENTRY("mfc140", "??0CRect@@QAE@UtagPOINT@@UtagSIZE@@@Z", 2)
    ARGENTRY("mfc140u", "??0CRect@@QEAA@UtagPOINT@@UtagSIZE@@@Z", 2)
    ARGENTRY("mfc140u", "??0CRect@@QAE@UtagPOINT@@UtagSIZE@@@Z", 2)
    ARGENTRY("mfc140", "??0CRect@@QEAA@UtagPOINT@@0@Z", 2)
    ARGENTRY("mfc140", "??0CRect@@QAE@UtagPOINT@@0@Z", 2)
    ARGENTRY("mfc140u", "??0CRect@@QEAA@UtagPOINT@@0@Z", 2)
    ARGENTRY("mfc140u", "??0CRect@@QAE@UtagPOINT@@0@Z", 2)
    ARGENTRY("mfc140", "?Width@CRect@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?Width@CRect@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?Width@CRect@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?Width@CRect@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?Height@CRect@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?Height@CRect@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?Height@CRect@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?Height@CRect@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?Size@CRect@@QEBA?AVCSize@@XZ", 0)
    ARGENTRY("mfc140", "?Size@CRect@@QBE?AVCSize@@XZ", 0)
    ARGENTRY("mfc140u", "?Size@CRect@@QEBA?AVCSize@@XZ", 0)
    ARGENTRY("mfc140u", "?Size@CRect@@QBE?AVCSize@@XZ", 0)
    ARGENTRY("mfc140", "?TopLeft@CRect@@QEAAAEAVCPoint@@XZ", 0)
    ARGENTRY("mfc140", "?TopLeft@CRect@@QAEAAVCPoint@@XZ", 0)
    ARGENTRY("mfc140u", "?TopLeft@CRect@@QEAAAEAVCPoint@@XZ", 0)
    ARGENTRY("mfc140u", "?TopLeft@CRect@@QAEAAVCPoint@@XZ", 0)
    ARGENTRY("mfc140", "?TopLeft@CRect@@QEBAAEBVCPoint@@XZ", 0)
    ARGENTRY("mfc140", "?TopLeft@CRect@@QBEABVCPoint@@XZ", 0)
    ARGENTRY("mfc140u", "?TopLeft@CRect@@QEBAAEBVCPoint@@XZ", 0)
    ARGENTRY("mfc140u", "?TopLeft@CRect@@QBEABVCPoint@@XZ", 0)
    ARGENTRY("mfc140", "?BottomRight@CRect@@QEAAAEAVCPoint@@XZ", 0)
    ARGENTRY("mfc140", "?BottomRight@CRect@@QAEAAVCPoint@@XZ", 0)
    ARGENTRY("mfc140u", "?BottomRight@CRect@@QEAAAEAVCPoint@@XZ", 0)
    ARGENTRY("mfc140u", "?BottomRight@CRect@@QAEAAVCPoint@@XZ", 0)
    ARGENTRY("mfc140", "?BottomRight@CRect@@QEBAAEBVCPoint@@XZ", 0)
    ARGENTRY("mfc140", "?BottomRight@CRect@@QBEABVCPoint@@XZ", 0)
    ARGENTRY("mfc140u", "?BottomRight@CRect@@QEBAAEBVCPoint@@XZ", 0)
    ARGENTRY("mfc140u", "?BottomRight@CRect@@QBEABVCPoint@@XZ", 0)
    ARGENTRY("mfc140", "?CenterPoint@CRect@@QEBA?AVCPoint@@XZ", 0)
    ARGENTRY("mfc140", "?CenterPoint@CRect@@QBE?AVCPoint@@XZ", 0)
    ARGENTRY("mfc140u", "?CenterPoint@CRect@@QEBA?AVCPoint@@XZ", 0)
    ARGENTRY("mfc140u", "?CenterPoint@CRect@@QBE?AVCPoint@@XZ", 0)
    ARGENTRY("mfc140", "?IsRectEmpty@CRect@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?IsRectEmpty@CRect@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?IsRectEmpty@CRect@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?IsRectEmpty@CRect@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?IsRectNull@CRect@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?IsRectNull@CRect@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?IsRectNull@CRect@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?IsRectNull@CRect@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?PtInRect@CRect@@QEBAHUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "?PtInRect@CRect@@QBEHUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "?PtInRect@CRect@@QEBAHUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "?PtInRect@CRect@@QBEHUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "?NormalizeRect@CRect@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?NormalizeRect@CRect@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?NormalizeRect@CRect@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?NormalizeRect@CRect@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?InflateRect@CRect@@QEAAXHH@Z", 2)
    ARGENTRY("mfc140", "?InflateRect@CRect@@QAEXHH@Z", 2)
    ARGENTRY("mfc140u", "?InflateRect@CRect@@QEAAXHH@Z", 2)
    ARGENTRY("mfc140u", "?InflateRect@CRect@@QAEXHH@Z", 2)
    ARGENTRY("mfc140", "?InflateRect@CRect@@QEAAXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "?InflateRect@CRect@@QAEXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "?InflateRect@CRect@@QEAAXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "?InflateRect@CRect@@QAEXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "?InflateRect@CRect@@QEAAXPEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "?InflateRect@CRect@@QAEXPBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "?InflateRect@CRect@@QEAAXPEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "?InflateRect@CRect@@QAEXPBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "?InflateRect@CRect@@QEAAXHHHH@Z", 4)
    ARGENTRY("mfc140", "?InflateRect@CRect@@QAEXHHHH@Z", 4)
    ARGENTRY("mfc140u", "?InflateRect@CRect@@QEAAXHHHH@Z", 4)
    ARGENTRY("mfc140u", "?InflateRect@CRect@@QAEXHHHH@Z", 4)
    ARGENTRY("mfc140", "?DeflateRect@CRect@@QEAAXHH@Z", 2)
    ARGENTRY("mfc140", "?DeflateRect@CRect@@QAEXHH@Z", 2)
    ARGENTRY("mfc140u", "?DeflateRect@CRect@@QEAAXHH@Z", 2)
    ARGENTRY("mfc140u", "?DeflateRect@CRect@@QAEXHH@Z", 2)
    ARGENTRY("mfc140", "?DeflateRect@CRect@@QEAAXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "?DeflateRect@CRect@@QAEXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "?DeflateRect@CRect@@QEAAXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "?DeflateRect@CRect@@QAEXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "?DeflateRect@CRect@@QEAAXPEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "?DeflateRect@CRect@@QAEXPBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "?DeflateRect@CRect@@QEAAXPEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "?DeflateRect@CRect@@QAEXPBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "?DeflateRect@CRect@@QEAAXHHHH@Z", 4)
    ARGENTRY("mfc140", "?DeflateRect@CRect@@QAEXHHHH@Z", 4)
    ARGENTRY("mfc140u", "?DeflateRect@CRect@@QEAAXHHHH@Z", 4)
    ARGENTRY("mfc140u", "?DeflateRect@CRect@@QAEXHHHH@Z", 4)
    ARGENTRY("mfc140", "?OffsetRect@CRect@@QEAAXHH@Z", 2)
    ARGENTRY("mfc140", "?OffsetRect@CRect@@QAEXHH@Z", 2)
    ARGENTRY("mfc140u", "?OffsetRect@CRect@@QEAAXHH@Z", 2)
    ARGENTRY("mfc140u", "?OffsetRect@CRect@@QAEXHH@Z", 2)
    ARGENTRY("mfc140", "?OffsetRect@CRect@@QEAAXUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "?OffsetRect@CRect@@QAEXUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "?OffsetRect@CRect@@QEAAXUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "?OffsetRect@CRect@@QAEXUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "?OffsetRect@CRect@@QEAAXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "?OffsetRect@CRect@@QAEXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "?OffsetRect@CRect@@QEAAXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "?OffsetRect@CRect@@QAEXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "?EqualRect@CRect@@QEBAHPEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "?EqualRect@CRect@@QBEHPBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "?EqualRect@CRect@@QEBAHPEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "?EqualRect@CRect@@QBEHPBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "?IntersectRect@CRect@@QEAAHPEBUtagRECT@@0@Z", 2)
    ARGENTRY("mfc140", "?IntersectRect@CRect@@QAEHPBUtagRECT@@0@Z", 2)
    ARGENTRY("mfc140u", "?IntersectRect@CRect@@QEAAHPEBUtagRECT@@0@Z", 2)
    ARGENTRY("mfc140u", "?IntersectRect@CRect@@QAEHPBUtagRECT@@0@Z", 2)
    ARGENTRY("mfc140", "?UnionRect@CRect@@QEAAHPEBUtagRECT@@0@Z", 2)
    ARGENTRY("mfc140", "?UnionRect@CRect@@QAEHPBUtagRECT@@0@Z", 2)
    ARGENTRY("mfc140u", "?UnionRect@CRect@@QEAAHPEBUtagRECT@@0@Z", 2)
    ARGENTRY("mfc140u", "?UnionRect@CRect@@QAEHPBUtagRECT@@0@Z", 2)
    ARGENTRY("mfc140", "?SubtractRect@CRect@@QEAAHPEBUtagRECT@@0@Z", 2)
    ARGENTRY("mfc140", "?SubtractRect@CRect@@QAEHPBUtagRECT@@0@Z", 2)
    ARGENTRY("mfc140u", "?SubtractRect@CRect@@QEAAHPEBUtagRECT@@0@Z", 2)
    ARGENTRY("mfc140u", "?SubtractRect@CRect@@QAEHPBUtagRECT@@0@Z", 2)
    ARGENTRY("mfc140", "?SetRect@CRect@@QEAAXHHHH@Z", 4)
    ARGENTRY("mfc140", "?SetRect@CRect@@QAEXHHHH@Z", 4)
    ARGENTRY("mfc140u", "?SetRect@CRect@@QEAAXHHHH@Z", 4)
    ARGENTRY("mfc140u", "?SetRect@CRect@@QAEXHHHH@Z", 4)
    ARGENTRY("mfc140", "?SetRectEmpty@CRect@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?SetRectEmpty@CRect@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?SetRectEmpty@CRect@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?SetRectEmpty@CRect@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?CopyRect@CRect@@QEAAXPEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "?CopyRect@CRect@@QAEXPBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "?CopyRect@CRect@@QEAAXPEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "?CopyRect@CRect@@QAEXPBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "??8CRect@@QEBAHAEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "??8CRect@@QBEHABUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "??8CRect@@QEBAHAEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "??8CRect@@QBEHABUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "??9CRect@@QEBAHAEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "??9CRect@@QBEHABUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "??9CRect@@QEBAHAEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "??9CRect@@QBEHABUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "??YCRect@@QEAAXUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??YCRect@@QAEXUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??YCRect@@QEAAXUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??YCRect@@QAEXUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??YCRect@@QEAAXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??YCRect@@QAEXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??YCRect@@QEAAXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??YCRect@@QAEXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??YCRect@@QEAAXPEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "??YCRect@@QAEXPBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "??YCRect@@QEAAXPEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "??YCRect@@QAEXPBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "??ZCRect@@QEAAXUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??ZCRect@@QAEXUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??ZCRect@@QEAAXUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??ZCRect@@QAEXUtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??ZCRect@@QEAAXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??ZCRect@@QAEXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??ZCRect@@QEAAXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??ZCRect@@QAEXUtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??ZCRect@@QEAAXPEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "??ZCRect@@QAEXPBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "??ZCRect@@QEAAXPEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "??ZCRect@@QAEXPBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "??_4CRect@@QEAAXAEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "??_4CRect@@QAEXABUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "??_4CRect@@QEAAXAEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "??_4CRect@@QAEXABUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "??_5CRect@@QEAAXAEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "??_5CRect@@QAEXABUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "??_5CRect@@QEAAXAEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "??_5CRect@@QAEXABUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "??HCRect@@QEBA?AV0@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??HCRect@@QBE?AV0@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??HCRect@@QEBA?AV0@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??HCRect@@QBE?AV0@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??GCRect@@QEBA?AV0@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??GCRect@@QBE?AV0@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??GCRect@@QEBA?AV0@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140u", "??GCRect@@QBE?AV0@UtagPOINT@@@Z", 1)
    ARGENTRY("mfc140", "??HCRect@@QEBA?AV0@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??HCRect@@QBE?AV0@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??HCRect@@QEBA?AV0@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??HCRect@@QBE?AV0@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??GCRect@@QEBA?AV0@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??GCRect@@QBE?AV0@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??GCRect@@QEBA?AV0@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140u", "??GCRect@@QBE?AV0@UtagSIZE@@@Z", 1)
    ARGENTRY("mfc140", "??HCRect@@QEBA?AV0@PEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "??HCRect@@QBE?AV0@PBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "??HCRect@@QEBA?AV0@PEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "??HCRect@@QBE?AV0@PBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "??GCRect@@QEBA?AV0@PEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "??GCRect@@QBE?AV0@PBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "??GCRect@@QEBA?AV0@PEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "??GCRect@@QBE?AV0@PBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "??ICRect@@QEBA?AV0@AEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "??ICRect@@QBE?AV0@ABUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "??ICRect@@QEBA?AV0@AEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "??ICRect@@QBE?AV0@ABUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "??UCRect@@QEBA?AV0@AEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "??UCRect@@QBE?AV0@ABUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "??UCRect@@QEBA?AV0@AEBUtagRECT@@@Z", 1)
    ARGENTRY("mfc140u", "??UCRect@@QBE?AV0@ABUtagRECT@@@Z", 1)
    ARGENTRY("mfc140", "??0CTimeSpan@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??0CTimeSpan@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??0CTimeSpan@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??0CTimeSpan@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??0CTimeSpan@@QEAA@_J@Z", 1)
    ARGENTRY("mfc140", "??0CTimeSpan@@QAE@_J@Z", 1)
    ARGENTRY("mfc140u", "??0CTimeSpan@@QEAA@_J@Z", 1)
    ARGENTRY("mfc140u", "??0CTimeSpan@@QAE@_J@Z", 1)
    ARGENTRY("mfc140", "??0CTimeSpan@@QEAA@JHHH@Z", 4)
    ARGENTRY("mfc140", "??0CTimeSpan@@QAE@JHHH@Z", 4)
    ARGENTRY("mfc140u", "??0CTimeSpan@@QEAA@JHHH@Z", 4)
    ARGENTRY("mfc140u", "??0CTimeSpan@@QAE@JHHH@Z", 4)
    ARGENTRY("mfc140", "?GetDays@CTimeSpan@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetDays@CTimeSpan@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetDays@CTimeSpan@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetDays@CTimeSpan@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetTotalHours@CTimeSpan@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetTotalHours@CTimeSpan@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetTotalHours@CTimeSpan@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetTotalHours@CTimeSpan@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetHours@CTimeSpan@@QEBAJXZ", 0)
    ARGENTRY("mfc140", "?GetHours@CTimeSpan@@QBEJXZ", 0)
    ARGENTRY("mfc140u", "?GetHours@CTimeSpan@@QEBAJXZ", 0)
    ARGENTRY("mfc140u", "?GetHours@CTimeSpan@@QBEJXZ", 0)
    ARGENTRY("mfc140", "?GetTotalMinutes@CTimeSpan@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetTotalMinutes@CTimeSpan@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetTotalMinutes@CTimeSpan@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetTotalMinutes@CTimeSpan@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetMinutes@CTimeSpan@@QEBAJXZ", 0)
    ARGENTRY("mfc140", "?GetMinutes@CTimeSpan@@QBEJXZ", 0)
    ARGENTRY("mfc140u", "?GetMinutes@CTimeSpan@@QEBAJXZ", 0)
    ARGENTRY("mfc140u", "?GetMinutes@CTimeSpan@@QBEJXZ", 0)
    ARGENTRY("mfc140", "?GetTotalSeconds@CTimeSpan@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetTotalSeconds@CTimeSpan@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetTotalSeconds@CTimeSpan@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetTotalSeconds@CTimeSpan@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetSeconds@CTimeSpan@@QEBAJXZ", 0)
    ARGENTRY("mfc140", "?GetSeconds@CTimeSpan@@QBEJXZ", 0)
    ARGENTRY("mfc140u", "?GetSeconds@CTimeSpan@@QEBAJXZ", 0)
    ARGENTRY("mfc140u", "?GetSeconds@CTimeSpan@@QBEJXZ", 0)
    ARGENTRY("mfc140", "?GetTimeSpan@CTimeSpan@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetTimeSpan@CTimeSpan@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetTimeSpan@CTimeSpan@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetTimeSpan@CTimeSpan@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "??HCTimeSpan@@QEBA?AV0@V0@@Z", 1)
    ARGENTRY("mfc140", "??HCTimeSpan@@QBE?AV0@V0@@Z", 1)
    ARGENTRY("mfc140u", "??HCTimeSpan@@QEBA?AV0@V0@@Z", 1)
    ARGENTRY("mfc140u", "??HCTimeSpan@@QBE?AV0@V0@@Z", 1)
    ARGENTRY("mfc140", "??GCTimeSpan@@QEBA?AV0@V0@@Z", 1)
    ARGENTRY("mfc140", "??GCTimeSpan@@QBE?AV0@V0@@Z", 1)
    ARGENTRY("mfc140u", "??GCTimeSpan@@QEBA?AV0@V0@@Z", 1)
    ARGENTRY("mfc140u", "??GCTimeSpan@@QBE?AV0@V0@@Z", 1)
    ARGENTRY("mfc140", "??YCTimeSpan@@QEAAAEAV0@V0@@Z", 1)
    ARGENTRY("mfc140", "??YCTimeSpan@@QAEAAV0@V0@@Z", 1)
    ARGENTRY("mfc140u", "??YCTimeSpan@@QEAAAEAV0@V0@@Z", 1)
    ARGENTRY("mfc140u", "??YCTimeSpan@@QAEAAV0@V0@@Z", 1)
    ARGENTRY("mfc140", "??ZCTimeSpan@@QEAAAEAV0@V0@@Z", 1)
    ARGENTRY("mfc140", "??ZCTimeSpan@@QAEAAV0@V0@@Z", 1)
    ARGENTRY("mfc140u", "??ZCTimeSpan@@QEAAAEAV0@V0@@Z", 1)
    ARGENTRY("mfc140u", "??ZCTimeSpan@@QAEAAV0@V0@@Z", 1)
    ARGENTRY("mfc140", "??8CTimeSpan@@QEBAHV0@@Z", 1)
    ARGENTRY("mfc140", "??8CTimeSpan@@QBEHV0@@Z", 1)
    ARGENTRY("mfc140u", "??8CTimeSpan@@QEBAHV0@@Z", 1)
    ARGENTRY("mfc140u", "??8CTimeSpan@@QBEHV0@@Z", 1)
    ARGENTRY("mfc140", "??9CTimeSpan@@QEBAHV0@@Z", 1)
    ARGENTRY("mfc140", "??9CTimeSpan@@QBEHV0@@Z", 1)
    ARGENTRY("mfc140u", "??9CTimeSpan@@QEBAHV0@@Z", 1)
    ARGENTRY("mfc140u", "??9CTimeSpan@@QBEHV0@@Z", 1)
    ARGENTRY("mfc140", "??MCTimeSpan@@QEBAHV0@@Z", 1)
    ARGENTRY("mfc140", "??MCTimeSpan@@QBEHV0@@Z", 1)
    ARGENTRY("mfc140u", "??MCTimeSpan@@QEBAHV0@@Z", 1)
    ARGENTRY("mfc140u", "??MCTimeSpan@@QBEHV0@@Z", 1)
    ARGENTRY("mfc140", "??OCTimeSpan@@QEBAHV0@@Z", 1)
    ARGENTRY("mfc140", "??OCTimeSpan@@QBEHV0@@Z", 1)
    ARGENTRY("mfc140u", "??OCTimeSpan@@QEBAHV0@@Z", 1)
    ARGENTRY("mfc140u", "??OCTimeSpan@@QBEHV0@@Z", 1)
    ARGENTRY("mfc140", "??NCTimeSpan@@QEBAHV0@@Z", 1)
    ARGENTRY("mfc140", "??NCTimeSpan@@QBEHV0@@Z", 1)
    ARGENTRY("mfc140u", "??NCTimeSpan@@QEBAHV0@@Z", 1)
    ARGENTRY("mfc140u", "??NCTimeSpan@@QBEHV0@@Z", 1)
    ARGENTRY("mfc140", "??PCTimeSpan@@QEBAHV0@@Z", 1)
    ARGENTRY("mfc140", "??PCTimeSpan@@QBEHV0@@Z", 1)
    ARGENTRY("mfc140u", "??PCTimeSpan@@QEBAHV0@@Z", 1)
    ARGENTRY("mfc140u", "??PCTimeSpan@@QBEHV0@@Z", 1)
    ARGENTRY("mfc140", "?Format@CTimeSpan@@QEBA?AV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@PEBD@Z", 1)
    ARGENTRY("mfc140", "?Format@CTimeSpan@@QBE?AV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@PBD@Z", 1)
    ARGENTRY("mfc140u", "?Format@CTimeSpan@@QEBA?AV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@PEBD@Z", 1)
    ARGENTRY("mfc140u", "?Format@CTimeSpan@@QBE?AV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@PBD@Z", 1)
    ARGENTRY("mfc140", "?Format@CTimeSpan@@QEBA?AV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@PEB_W@Z", 1)
    ARGENTRY("mfc140", "?Format@CTimeSpan@@QBE?AV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@PB_W@Z", 1)
    ARGENTRY("mfc140u", "?Format@CTimeSpan@@QEBA?AV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@PEB_W@Z", 1)
    ARGENTRY("mfc140u", "?Format@CTimeSpan@@QBE?AV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@PB_W@Z", 1)
    ARGENTRY("mfc140", "??0CTime@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??0CTime@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??0CTime@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??0CTime@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??0CTime@@QEAA@_J@Z", 1)
    ARGENTRY("mfc140", "??0CTime@@QAE@_J@Z", 1)
    ARGENTRY("mfc140u", "??0CTime@@QEAA@_J@Z", 1)
    ARGENTRY("mfc140u", "??0CTime@@QAE@_J@Z", 1)
    ARGENTRY("mfc140", "??0CTime@@QEAA@HHHHHHH@Z", 7)
    ARGENTRY("mfc140", "??0CTime@@QAE@HHHHHHH@Z", 7)
    ARGENTRY("mfc140u", "??0CTime@@QEAA@HHHHHHH@Z", 7)
    ARGENTRY("mfc140u", "??0CTime@@QAE@HHHHHHH@Z", 7)
    ARGENTRY("mfc140", "??0CTime@@QEAA@AEBV0@@Z", 1)
    ARGENTRY("mfc140", "??0CTime@@QAE@ABV0@@Z", 1)
    ARGENTRY("mfc140u", "??0CTime@@QEAA@AEBV0@@Z", 1)
    ARGENTRY("mfc140u", "??0CTime@@QAE@ABV0@@Z", 1)
    ARGENTRY("mfc140", "??4CTime@@QEAAAEAV0@AEBV0@@Z", 1)
    ARGENTRY("mfc140", "??4CTime@@QAEAAV0@ABV0@@Z", 1)
    ARGENTRY("mfc140u", "??4CTime@@QEAAAEAV0@AEBV0@@Z", 1)
    ARGENTRY("mfc140u", "??4CTime@@QAEAAV0@ABV0@@Z", 1)
    ARGENTRY("mfc140", "??4CTime@@QEAAAEAV0@_J@Z", 1)
    ARGENTRY("mfc140", "??4CTime@@QAEAAV0@_J@Z", 1)
    ARGENTRY("mfc140u", "??4CTime@@QEAAAEAV0@_J@Z", 1)
    ARGENTRY("mfc140u", "??4CTime@@QAEAAV0@_J@Z", 1)
    ARGENTRY("mfc140", "?GetTime@CTime@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetTime@CTime@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetTime@CTime@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetTime@CTime@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetYear@CTime@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?GetYear@CTime@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?GetYear@CTime@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?GetYear@CTime@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?GetMonth@CTime@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?GetMonth@CTime@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?GetMonth@CTime@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?GetMonth@CTime@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?GetDay@CTime@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?GetDay@CTime@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?GetDay@CTime@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?GetDay@CTime@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?GetHour@CTime@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?GetHour@CTime@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?GetHour@CTime@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?GetHour@CTime@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?GetMinute@CTime@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?GetMinute@CTime@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?GetMinute@CTime@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?GetMinute@CTime@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?GetSecond@CTime@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?GetSecond@CTime@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?GetSecond@CTime@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?GetSecond@CTime@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?GetDayOfWeek@CTime@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?GetDayOfWeek@CTime@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?GetDayOfWeek@CTime@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?GetDayOfWeek@CTime@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?GetDayOfYear@CTime@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?GetDayOfYear@CTime@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?GetDayOfYear@CTime@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?GetDayOfYear@CTime@@QBEHXZ", 0)
    ARGENTRY("mfc140", "??HCTime@@QEBA?AV0@VCTimeSpan@@@Z", 1)
    ARGENTRY("mfc140", "??HCTime@@QBE?AV0@VCTimeSpan@@@Z", 1)
    ARGENTRY("mfc140u", "??HCTime@@QEBA?AV0@VCTimeSpan@@@Z", 1)
    ARGENTRY("mfc140u", "??HCTime@@QBE?AV0@VCTimeSpan@@@Z", 1)
    ARGENTRY("mfc140", "??GCTime@@QEBA?AV0@VCTimeSpan@@@Z", 1)
    ARGENTRY("mfc140", "??GCTime@@QBE?AV0@VCTimeSpan@@@Z", 1)
    ARGENTRY("mfc140u", "??GCTime@@QEBA?AV0@VCTimeSpan@@@Z", 1)
    ARGENTRY("mfc140u", "??GCTime@@QBE?AV0@VCTimeSpan@@@Z", 1)
    ARGENTRY("mfc140", "??GCTime@@QEBA?AVCTimeSpan@@V0@@Z", 1)
    ARGENTRY("mfc140", "??GCTime@@QBE?AVCTimeSpan@@V0@@Z", 1)
    ARGENTRY("mfc140u", "??GCTime@@QEBA?AVCTimeSpan@@V0@@Z", 1)
    ARGENTRY("mfc140u", "??GCTime@@QBE?AVCTimeSpan@@V0@@Z", 1)
    ARGENTRY("mfc140", "??YCTime@@QEAAAEAV0@VCTimeSpan@@@Z", 1)
    ARGENTRY("mfc140", "??YCTime@@QAEAAV0@VCTimeSpan@@@Z", 1)
    ARGENTRY("mfc140u", "??YCTime@@QEAAAEAV0@VCTimeSpan@@@Z", 1)
    ARGENTRY("mfc140u", "??YCTime@@QAEAAV0@VCTimeSpan@@@Z", 1)
    ARGENTRY("mfc140", "??ZCTime@@QEAAAEAV0@VCTimeSpan@@@Z", 1)
    ARGENTRY("mfc140", "??ZCTime@@QAEAAV0@VCTimeSpan@@@Z", 1)
    ARGENTRY("mfc140u", "??ZCTime@@QEAAAEAV0@VCTimeSpan@@@Z", 1)
    ARGENTRY("mfc140u", "??ZCTime@@QAEAAV0@VCTimeSpan@@@Z", 1)
    ARGENTRY("mfc140", "??8CTime@@QEBAHV0@@Z", 1)
    ARGENTRY("mfc140", "??8CTime@@QBEHV0@@Z", 1)
    ARGENTRY("mfc140u", "??8CTime@@QEBAHV0@@Z", 1)
    ARGENTRY("mfc140u", "??8CTime@@QBEHV0@@Z", 1)
    ARGENTRY("mfc140", "??9CTime@@QEBAHV0@@Z", 1)
    ARGENTRY("mfc140", "??9CTime@@QBEHV0@@Z", 1)
    ARGENTRY("mfc140u", "??9CTime@@QEBAHV0@@Z", 1)
    ARGENTRY("mfc140u", "??9CTime@@QBEHV0@@Z", 1)
    ARGENTRY("mfc140", "??MCTime@@QEBAHV0@@Z", 1)
    ARGENTRY("mfc140", "??MCTime@@QBEHV0@@Z", 1)
    ARGENTRY("mfc140u", "??MCTime@@QEBAHV0@@Z", 1)
    ARGENTRY("mfc140u", "??MCTime@@QBEHV0@@Z", 1)
    ARGENTRY("mfc140", "??OCTime@@QEBAHV0@@Z", 1)
    ARGENTRY("mfc140", "??OCTime@@QBEHV0@@Z", 1)
    ARGENTRY("mfc140u", "??OCTime@@QEBAHV0@@Z", 1)
    ARGENTRY("mfc140u", "??OCTime@@QBEHV0@@Z", 1)
    ARGENTRY("mfc140", "??NCTime@@QEBAHV0@@Z", 1)
    ARGENTRY("mfc140", "??NCTime@@QBEHV0@@Z", 1)
    ARGENTRY("mfc140u", "??NCTime@@QEBAHV0@@Z", 1)
    ARGENTRY("mfc140u", "??NCTime@@QBEHV0@@Z", 1)
    ARGENTRY("mfc140", "??PCTime@@QEBAHV0@@Z", 1)
    ARGENTRY("mfc140", "??PCTime@@QBEHV0@@Z", 1)
    ARGENTRY("mfc140u", "??PCTime@@QEBAHV0@@Z", 1)
    ARGENTRY("mfc140u", "??PCTime@@QBEHV0@@Z", 1)
    ARGENTRY("mfc140", "?Format@CTime@@QEBA?AV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@PEBD@Z", 1)
    ARGENTRY("mfc140", "?Format@CTime@@QBE?AV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@PBD@Z", 1)
    ARGENTRY("mfc140u", "?Format@CTime@@QEBA?AV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@PEBD@Z", 1)
    ARGENTRY("mfc140u", "?Format@CTime@@QBE?AV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@PBD@Z", 1)
    ARGENTRY("mfc140", "?Format@CTime@@QEBA?AV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@PEB_W@Z", 1)
    ARGENTRY("mfc140", "?Format@CTime@@QBE?AV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@PB_W@Z", 1)
    ARGENTRY("mfc140u", "?Format@CTime@@QEBA?AV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@PEB_W@Z", 1)
    ARGENTRY("mfc140u", "?Format@CTime@@QBE?AV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@PB_W@Z", 1)
    ARGENTRY("mfc140", "?FormatGmt@CTime@@QEBA?AV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@PEBD@Z", 1)
    ARGENTRY("mfc140", "?FormatGmt@CTime@@QBE?AV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@PBD@Z", 1)
    ARGENTRY("mfc140u", "?FormatGmt@CTime@@QEBA?AV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@PEBD@Z", 1)
    ARGENTRY("mfc140u", "?FormatGmt@CTime@@QBE?AV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@PBD@Z", 1)
    ARGENTRY("mfc140", "?FormatGmt@CTime@@QEBA?AV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@PEB_W@Z", 1)
    ARGENTRY("mfc140", "?FormatGmt@CTime@@QBE?AV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@PB_W@Z", 1)
    ARGENTRY("mfc140u", "?FormatGmt@CTime@@QEBA?AV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@PEB_W@Z", 1)
    ARGENTRY("mfc140u", "?FormatGmt@CTime@@QBE?AV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@PB_W@Z", 1)
    ARGENTRY("mfc140", "?GetCurrentTime@CTime@@SA?AV1@XZ", 0)
    ARGENTRY("mfc140u", "?GetCurrentTime@CTime@@SA?AV1@XZ", 0)
    ARGENTRY("mfc140", "??0CByteArray@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??0CByteArray@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??0CByteArray@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??0CByteArray@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??1CByteArray@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CByteArray@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CByteArray@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CByteArray@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?GetSize@CByteArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetSize@CByteArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CByteArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CByteArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetCount@CByteArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetCount@CByteArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CByteArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CByteArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetUpperBound@CByteArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetUpperBound@CByteArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetUpperBound@CByteArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetUpperBound@CByteArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CByteArray@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CByteArray@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CByteArray@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CByteArray@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?SetSize@CByteArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140", "?SetSize@CByteArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140u", "?SetSize@CByteArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140u", "?SetSize@CByteArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140", "?FreeExtra@CByteArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?FreeExtra@CByteArray@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?FreeExtra@CByteArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?FreeExtra@CByteArray@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?RemoveAll@CByteArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?RemoveAll@CByteArray@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CByteArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CByteArray@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?GetAt@CByteArray@@QEBAE_J@Z", 1)
    ARGENTRY("mfc140", "?GetAt@CByteArray@@QBEE_J@Z", 1)
    ARGENTRY("mfc140u", "?GetAt@CByteArray@@QEBAE_J@Z", 1)
    ARGENTRY("mfc140u", "?GetAt@CByteArray@@QBEE_J@Z", 1)
    ARGENTRY("mfc140", "?SetAt@CByteArray@@QEAAX_JE@Z", 2)
    ARGENTRY("mfc140", "?SetAt@CByteArray@@QAEX_JE@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CByteArray@@QEAAX_JE@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CByteArray@@QAEX_JE@Z", 2)
    ARGENTRY("mfc140", "?ElementAt@CByteArray@@QEAAAEAE_J@Z", 1)
    ARGENTRY("mfc140", "?ElementAt@CByteArray@@QAEAAE_J@Z", 1)
    ARGENTRY("mfc140u", "?ElementAt@CByteArray@@QEAAAEAE_J@Z", 1)
    ARGENTRY("mfc140u", "?ElementAt@CByteArray@@QAEAAE_J@Z", 1)
    ARGENTRY("mfc140", "?GetData@CByteArray@@QEBAPEBEXZ", 0)
    ARGENTRY("mfc140", "?GetData@CByteArray@@QBEPBEXZ", 0)
    ARGENTRY("mfc140u", "?GetData@CByteArray@@QEBAPEBEXZ", 0)
    ARGENTRY("mfc140u", "?GetData@CByteArray@@QBEPBEXZ", 0)
    ARGENTRY("mfc140", "?GetData@CByteArray@@QEAAPEAEXZ", 0)
    ARGENTRY("mfc140", "?GetData@CByteArray@@QAEPAEXZ", 0)
    ARGENTRY("mfc140u", "?GetData@CByteArray@@QEAAPEAEXZ", 0)
    ARGENTRY("mfc140u", "?GetData@CByteArray@@QAEPAEXZ", 0)
    ARGENTRY("mfc140", "?SetAtGrow@CByteArray@@QEAAX_JE@Z", 2)
    ARGENTRY("mfc140", "?SetAtGrow@CByteArray@@QAEX_JE@Z", 2)
    ARGENTRY("mfc140u", "?SetAtGrow@CByteArray@@QEAAX_JE@Z", 2)
    ARGENTRY("mfc140u", "?SetAtGrow@CByteArray@@QAEX_JE@Z", 2)
    ARGENTRY("mfc140", "?Add@CByteArray@@QEAA_JE@Z", 1)
    ARGENTRY("mfc140", "?Add@CByteArray@@QAE_JE@Z", 1)
    ARGENTRY("mfc140u", "?Add@CByteArray@@QEAA_JE@Z", 1)
    ARGENTRY("mfc140u", "?Add@CByteArray@@QAE_JE@Z", 1)
    ARGENTRY("mfc140", "?Append@CByteArray@@QEAA_JAEBV1@@Z", 1)
    ARGENTRY("mfc140", "?Append@CByteArray@@QAE_JABV1@@Z", 1)
    ARGENTRY("mfc140u", "?Append@CByteArray@@QEAA_JAEBV1@@Z", 1)
    ARGENTRY("mfc140u", "?Append@CByteArray@@QAE_JABV1@@Z", 1)
    ARGENTRY("mfc140", "?Copy@CByteArray@@QEAAXAEBV1@@Z", 1)
    ARGENTRY("mfc140", "?Copy@CByteArray@@QAEXABV1@@Z", 1)
    ARGENTRY("mfc140u", "?Copy@CByteArray@@QEAAXAEBV1@@Z", 1)
    ARGENTRY("mfc140u", "?Copy@CByteArray@@QAEXABV1@@Z", 1)
    ARGENTRY("mfc140", "?InsertAt@CByteArray@@QEAAX_JE0@Z", 3)
    ARGENTRY("mfc140", "?InsertAt@CByteArray@@QAEX_JE0@Z", 3)
    ARGENTRY("mfc140u", "?InsertAt@CByteArray@@QEAAX_JE0@Z", 3)
    ARGENTRY("mfc140u", "?InsertAt@CByteArray@@QAEX_JE0@Z", 3)
    ARGENTRY("mfc140", "?InsertAt@CByteArray@@QEAAX_JPEAV1@@Z", 2)
    ARGENTRY("mfc140", "?InsertAt@CByteArray@@QAEX_JPAV1@@Z", 2)
    ARGENTRY("mfc140u", "?InsertAt@CByteArray@@QEAAX_JPEAV1@@Z", 2)
    ARGENTRY("mfc140u", "?InsertAt@CByteArray@@QAEX_JPAV1@@Z", 2)
    ARGENTRY("mfc140", "?RemoveAt@CByteArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140", "?RemoveAt@CByteArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140u", "?RemoveAt@CByteArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140u", "?RemoveAt@CByteArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140", "??ACByteArray@@QEBAE_J@Z", 1)
    ARGENTRY("mfc140", "??ACByteArray@@QBEE_J@Z", 1)
    ARGENTRY("mfc140u", "??ACByteArray@@QEBAE_J@Z", 1)
    ARGENTRY("mfc140u", "??ACByteArray@@QBEE_J@Z", 1)
    ARGENTRY("mfc140", "??ACByteArray@@QEAAAEAE_J@Z", 1)
    ARGENTRY("mfc140", "??ACByteArray@@QAEAAE_J@Z", 1)
    ARGENTRY("mfc140u", "??ACByteArray@@QEAAAEAE_J@Z", 1)
    ARGENTRY("mfc140u", "??ACByteArray@@QAEAAE_J@Z", 1)
    ARGENTRY("mfc140", "??0CWordArray@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??0CWordArray@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??0CWordArray@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??0CWordArray@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??1CWordArray@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CWordArray@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CWordArray@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CWordArray@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?GetSize@CWordArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetSize@CWordArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CWordArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CWordArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetCount@CWordArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetCount@CWordArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CWordArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CWordArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetUpperBound@CWordArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetUpperBound@CWordArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetUpperBound@CWordArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetUpperBound@CWordArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CWordArray@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CWordArray@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CWordArray@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CWordArray@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?SetSize@CWordArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140", "?SetSize@CWordArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140u", "?SetSize@CWordArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140u", "?SetSize@CWordArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140", "?FreeExtra@CWordArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?FreeExtra@CWordArray@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?FreeExtra@CWordArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?FreeExtra@CWordArray@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?RemoveAll@CWordArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?RemoveAll@CWordArray@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CWordArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CWordArray@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?GetAt@CWordArray@@QEBAG_J@Z", 1)
    ARGENTRY("mfc140", "?GetAt@CWordArray@@QBEG_J@Z", 1)
    ARGENTRY("mfc140u", "?GetAt@CWordArray@@QEBAG_J@Z", 1)
    ARGENTRY("mfc140u", "?GetAt@CWordArray@@QBEG_J@Z", 1)
    ARGENTRY("mfc140", "?SetAt@CWordArray@@QEAAX_JG@Z", 2)
    ARGENTRY("mfc140", "?SetAt@CWordArray@@QAEX_JG@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CWordArray@@QEAAX_JG@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CWordArray@@QAEX_JG@Z", 2)
    ARGENTRY("mfc140", "?ElementAt@CWordArray@@QEAAAEAG_J@Z", 1)
    ARGENTRY("mfc140", "?ElementAt@CWordArray@@QAEAAG_J@Z", 1)
    ARGENTRY("mfc140u", "?ElementAt@CWordArray@@QEAAAEAG_J@Z", 1)
    ARGENTRY("mfc140u", "?ElementAt@CWordArray@@QAEAAG_J@Z", 1)
    ARGENTRY("mfc140", "?GetData@CWordArray@@QEBAPEBGXZ", 0)
    ARGENTRY("mfc140", "?GetData@CWordArray@@QBEPBGXZ", 0)
    ARGENTRY("mfc140u", "?GetData@CWordArray@@QEBAPEBGXZ", 0)
    ARGENTRY("mfc140u", "?GetData@CWordArray@@QBEPBGXZ", 0)
    ARGENTRY("mfc140", "?GetData@CWordArray@@QEAAPEAGXZ", 0)
    ARGENTRY("mfc140", "?GetData@CWordArray@@QAEPAGXZ", 0)
    ARGENTRY("mfc140u", "?GetData@CWordArray@@QEAAPEAGXZ", 0)
    ARGENTRY("mfc140u", "?GetData@CWordArray@@QAEPAGXZ", 0)
    ARGENTRY("mfc140", "?SetAtGrow@CWordArray@@QEAAX_JG@Z", 2)
    ARGENTRY("mfc140", "?SetAtGrow@CWordArray@@QAEX_JG@Z", 2)
    ARGENTRY("mfc140u", "?SetAtGrow@CWordArray@@QEAAX_JG@Z", 2)
    ARGENTRY("mfc140u", "?SetAtGrow@CWordArray@@QAEX_JG@Z", 2)
    ARGENTRY("mfc140", "?Add@CWordArray@@QEAA_JG@Z", 1)
    ARGENTRY("mfc140", "?Add@CWordArray@@QAE_JG@Z", 1)
    ARGENTRY("mfc140u", "?Add@CWordArray@@QEAA_JG@Z", 1)
    ARGENTRY("mfc140u", "?Add@CWordArray@@QAE_JG@Z", 1)
    ARGENTRY("mfc140", "?Append@CWordArray@@QEAA_JAEBV1@@Z", 1)
    ARGENTRY("mfc140", "?Append@CWordArray@@QAE_JABV1@@Z", 1)
    ARGENTRY("mfc140u", "?Append@CWordArray@@QEAA_JAEBV1@@Z", 1)
    ARGENTRY("mfc140u", "?Append@CWordArray@@QAE_JABV1@@Z", 1)
    ARGENTRY("mfc140", "?Copy@CWordArray@@QEAAXAEBV1@@Z", 1)
    ARGENTRY("mfc140", "?Copy@CWordArray@@QAEXABV1@@Z", 1)
    ARGENTRY("mfc140u", "?Copy@CWordArray@@QEAAXAEBV1@@Z", 1)
    ARGENTRY("mfc140u", "?Copy@CWordArray@@QAEXABV1@@Z", 1)
    ARGENTRY("mfc140", "?InsertAt@CWordArray@@QEAAX_JG0@Z", 3)
    ARGENTRY("mfc140", "?InsertAt@CWordArray@@QAEX_JG0@Z", 3)
    ARGENTRY("mfc140u", "?InsertAt@CWordArray@@QEAAX_JG0@Z", 3)
    ARGENTRY("mfc140u", "?InsertAt@CWordArray@@QAEX_JG0@Z", 3)
    ARGENTRY("mfc140", "?InsertAt@CWordArray@@QEAAX_JPEAV1@@Z", 2)
    ARGENTRY("mfc140", "?InsertAt@CWordArray@@QAEX_JPAV1@@Z", 2)
    ARGENTRY("mfc140u", "?InsertAt@CWordArray@@QEAAX_JPEAV1@@Z", 2)
    ARGENTRY("mfc140u", "?InsertAt@CWordArray@@QAEX_JPAV1@@Z", 2)
    ARGENTRY("mfc140", "?RemoveAt@CWordArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140", "?RemoveAt@CWordArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140u", "?RemoveAt@CWordArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140u", "?RemoveAt@CWordArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140", "??ACWordArray@@QEBAG_J@Z", 1)
    ARGENTRY("mfc140", "??ACWordArray@@QBEG_J@Z", 1)
    ARGENTRY("mfc140u", "??ACWordArray@@QEBAG_J@Z", 1)
    ARGENTRY("mfc140u", "??ACWordArray@@QBEG_J@Z", 1)
    ARGENTRY("mfc140", "??ACWordArray@@QEAAAEAG_J@Z", 1)
    ARGENTRY("mfc140", "??ACWordArray@@QAEAAG_J@Z", 1)
    ARGENTRY("mfc140u", "??ACWordArray@@QEAAAEAG_J@Z", 1)
    ARGENTRY("mfc140u", "??ACWordArray@@QAEAAG_J@Z", 1)
    ARGENTRY("mfc140", "??0CDWordArray@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??0CDWordArray@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??0CDWordArray@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??0CDWordArray@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??1CDWordArray@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CDWordArray@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CDWordArray@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CDWordArray@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?GetSize@CDWordArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetSize@CDWordArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CDWordArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CDWordArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetCount@CDWordArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetCount@CDWordArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CDWordArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CDWordArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetUpperBound@CDWordArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetUpperBound@CDWordArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetUpperBound@CDWordArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetUpperBound@CDWordArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CDWordArray@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CDWordArray@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CDWordArray@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CDWordArray@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?SetSize@CDWordArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140", "?SetSize@CDWordArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140u", "?SetSize@CDWordArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140u", "?SetSize@CDWordArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140", "?FreeExtra@CDWordArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?FreeExtra@CDWordArray@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?FreeExtra@CDWordArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?FreeExtra@CDWordArray@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?RemoveAll@CDWordArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?RemoveAll@CDWordArray@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CDWordArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CDWordArray@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?GetAt@CDWordArray@@QEBAK_J@Z", 1)
    ARGENTRY("mfc140", "?GetAt@CDWordArray@@QBEK_J@Z", 1)
    ARGENTRY("mfc140u", "?GetAt@CDWordArray@@QEBAK_J@Z", 1)
    ARGENTRY("mfc140u", "?GetAt@CDWordArray@@QBEK_J@Z", 1)
    ARGENTRY("mfc140", "?SetAt@CDWordArray@@QEAAX_JK@Z", 2)
    ARGENTRY("mfc140", "?SetAt@CDWordArray@@QAEX_JK@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CDWordArray@@QEAAX_JK@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CDWordArray@@QAEX_JK@Z", 2)
    ARGENTRY("mfc140", "?ElementAt@CDWordArray@@QEAAAEAK_J@Z", 1)
    ARGENTRY("mfc140", "?ElementAt@CDWordArray@@QAEAAK_J@Z", 1)
    ARGENTRY("mfc140u", "?ElementAt@CDWordArray@@QEAAAEAK_J@Z", 1)
    ARGENTRY("mfc140u", "?ElementAt@CDWordArray@@QAEAAK_J@Z", 1)
    ARGENTRY("mfc140", "?GetData@CDWordArray@@QEBAPEBKXZ", 0)
    ARGENTRY("mfc140", "?GetData@CDWordArray@@QBEPBKXZ", 0)
    ARGENTRY("mfc140u", "?GetData@CDWordArray@@QEBAPEBKXZ", 0)
    ARGENTRY("mfc140u", "?GetData@CDWordArray@@QBEPBKXZ", 0)
    ARGENTRY("mfc140", "?GetData@CDWordArray@@QEAAPEAKXZ", 0)
    ARGENTRY("mfc140", "?GetData@CDWordArray@@QAEPAKXZ", 0)
    ARGENTRY("mfc140u", "?GetData@CDWordArray@@QEAAPEAKXZ", 0)
    ARGENTRY("mfc140u", "?GetData@CDWordArray@@QAEPAKXZ", 0)
    ARGENTRY("mfc140", "?SetAtGrow@CDWordArray@@QEAAX_JK@Z", 2)
    ARGENTRY("mfc140", "?SetAtGrow@CDWordArray@@QAEX_JK@Z", 2)
    ARGENTRY("mfc140u", "?SetAtGrow@CDWordArray@@QEAAX_JK@Z", 2)
    ARGENTRY("mfc140u", "?SetAtGrow@CDWordArray@@QAEX_JK@Z", 2)
    ARGENTRY("mfc140", "?Add@CDWordArray@@QEAA_JK@Z", 1)
    ARGENTRY("mfc140", "?Add@CDWordArray@@QAE_JK@Z", 1)
    ARGENTRY("mfc140u", "?Add@CDWordArray@@QEAA_JK@Z", 1)
    ARGENTRY("mfc140u", "?Add@CDWordArray@@QAE_JK@Z", 1)
    ARGENTRY("mfc140", "?Append@CDWordArray@@QEAA_JAEBV1@@Z", 1)
    ARGENTRY("mfc140", "?Append@CDWordArray@@QAE_JABV1@@Z", 1)
    ARGENTRY("mfc140u", "?Append@CDWordArray@@QEAA_JAEBV1@@Z", 1)
    ARGENTRY("mfc140u", "?Append@CDWordArray@@QAE_JABV1@@Z", 1)
    ARGENTRY("mfc140", "?Copy@CDWordArray@@QEAAXAEBV1@@Z", 1)
    ARGENTRY("mfc140", "?Copy@CDWordArray@@QAEXABV1@@Z", 1)
    ARGENTRY("mfc140u", "?Copy@CDWordArray@@QEAAXAEBV1@@Z", 1)
    ARGENTRY("mfc140u", "?Copy@CDWordArray@@QAEXABV1@@Z", 1)
    ARGENTRY("mfc140", "?InsertAt@CDWordArray@@QEAAX_JK0@Z", 3)
    ARGENTRY("mfc140", "?InsertAt@CDWordArray@@QAEX_JK0@Z", 3)
    ARGENTRY("mfc140u", "?InsertAt@CDWordArray@@QEAAX_JK0@Z", 3)
    ARGENTRY("mfc140u", "?InsertAt@CDWordArray@@QAEX_JK0@Z", 3)
    ARGENTRY("mfc140", "?InsertAt@CDWordArray@@QEAAX_JPEAV1@@Z", 2)
    ARGENTRY("mfc140", "?InsertAt@CDWordArray@@QAEX_JPAV1@@Z", 2)
    ARGENTRY("mfc140u", "?InsertAt@CDWordArray@@QEAAX_JPEAV1@@Z", 2)
    ARGENTRY("mfc140u", "?InsertAt@CDWordArray@@QAEX_JPAV1@@Z", 2)
    ARGENTRY("mfc140", "?RemoveAt@CDWordArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140", "?RemoveAt@CDWordArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140u", "?RemoveAt@CDWordArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140u", "?RemoveAt@CDWordArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140", "??ACDWordArray@@QEBAK_J@Z", 1)
    ARGENTRY("mfc140", "??ACDWordArray@@QBEK_J@Z", 1)
    ARGENTRY("mfc140u", "??ACDWordArray@@QEBAK_J@Z", 1)
    ARGENTRY("mfc140u", "??ACDWordArray@@QBEK_J@Z", 1)
    ARGENTRY("mfc140", "??ACDWordArray@@QEAAAEAK_J@Z", 1)
    ARGENTRY("mfc140", "??ACDWordArray@@QAEAAK_J@Z", 1)
    ARGENTRY("mfc140u", "??ACDWordArray@@QEAAAEAK_J@Z", 1)
    ARGENTRY("mfc140u", "??ACDWordArray@@QAEAAK_J@Z", 1)
    ARGENTRY("mfc140", "??0CUIntArray@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??0CUIntArray@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??0CUIntArray@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??0CUIntArray@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??1CUIntArray@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CUIntArray@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CUIntArray@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CUIntArray@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?GetSize@CUIntArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetSize@CUIntArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CUIntArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CUIntArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetCount@CUIntArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetCount@CUIntArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CUIntArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CUIntArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetUpperBound@CUIntArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetUpperBound@CUIntArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetUpperBound@CUIntArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetUpperBound@CUIntArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CUIntArray@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CUIntArray@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CUIntArray@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CUIntArray@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?SetSize@CUIntArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140", "?SetSize@CUIntArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140u", "?SetSize@CUIntArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140u", "?SetSize@CUIntArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140", "?FreeExtra@CUIntArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?FreeExtra@CUIntArray@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?FreeExtra@CUIntArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?FreeExtra@CUIntArray@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?RemoveAll@CUIntArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?RemoveAll@CUIntArray@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CUIntArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CUIntArray@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?GetAt@CUIntArray@@QEBAI_J@Z", 1)
    ARGENTRY("mfc140", "?GetAt@CUIntArray@@QBEI_J@Z", 1)
    ARGENTRY("mfc140u", "?GetAt@CUIntArray@@QEBAI_J@Z", 1)
    ARGENTRY("mfc140u", "?GetAt@CUIntArray@@QBEI_J@Z", 1)
    ARGENTRY("mfc140", "?SetAt@CUIntArray@@QEAAX_JI@Z", 2)
    ARGENTRY("mfc140", "?SetAt@CUIntArray@@QAEX_JI@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CUIntArray@@QEAAX_JI@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CUIntArray@@QAEX_JI@Z", 2)
    ARGENTRY("mfc140", "?ElementAt@CUIntArray@@QEAAAEAI_J@Z", 1)
    ARGENTRY("mfc140", "?ElementAt@CUIntArray@@QAEAAI_J@Z", 1)
    ARGENTRY("mfc140u", "?ElementAt@CUIntArray@@QEAAAEAI_J@Z", 1)
    ARGENTRY("mfc140u", "?ElementAt@CUIntArray@@QAEAAI_J@Z", 1)
    ARGENTRY("mfc140", "?GetData@CUIntArray@@QEBAPEBIXZ", 0)
    ARGENTRY("mfc140", "?GetData@CUIntArray@@QBEPBIXZ", 0)
    ARGENTRY("mfc140u", "?GetData@CUIntArray@@QEBAPEBIXZ", 0)
    ARGENTRY("mfc140u", "?GetData@CUIntArray@@QBEPBIXZ", 0)
    ARGENTRY("mfc140", "?GetData@CUIntArray@@QEAAPEAIXZ", 0)
    ARGENTRY("mfc140", "?GetData@CUIntArray@@QAEPAIXZ", 0)
    ARGENTRY("mfc140u", "?GetData@CUIntArray@@QEAAPEAIXZ", 0)
    ARGENTRY("mfc140u", "?GetData@CUIntArray@@QAEPAIXZ", 0)
    ARGENTRY("mfc140", "?SetAtGrow@CUIntArray@@QEAAX_JI@Z", 2)
    ARGENTRY("mfc140", "?SetAtGrow@CUIntArray@@QAEX_JI@Z", 2)
    ARGENTRY("mfc140u", "?SetAtGrow@CUIntArray@@QEAAX_JI@Z", 2)
    ARGENTRY("mfc140u", "?SetAtGrow@CUIntArray@@QAEX_JI@Z", 2)
    ARGENTRY("mfc140", "?Add@CUIntArray@@QEAA_JI@Z", 1)
    ARGENTRY("mfc140", "?Add@CUIntArray@@QAE_JI@Z", 1)
    ARGENTRY("mfc140u", "?Add@CUIntArray@@QEAA_JI@Z", 1)
    ARGENTRY("mfc140u", "?Add@CUIntArray@@QAE_JI@Z", 1)
    ARGENTRY("mfc140", "?Append@CUIntArray@@QEAA_JAEBV1@@Z", 1)
    ARGENTRY("mfc140", "?Append@CUIntArray@@QAE_JABV1@@Z", 1)
    ARGENTRY("mfc140u", "?Append@CUIntArray@@QEAA_JAEBV1@@Z", 1)
    ARGENTRY("mfc140u", "?Append@CUIntArray@@QAE_JABV1@@Z", 1)
    ARGENTRY("mfc140", "?Copy@CUIntArray@@QEAAXAEBV1@@Z", 1)
    ARGENTRY("mfc140", "?Copy@CUIntArray@@QAEXABV1@@Z", 1)
    ARGENTRY("mfc140u", "?Copy@CUIntArray@@QEAAXAEBV1@@Z", 1)
    ARGENTRY("mfc140u", "?Copy@CUIntArray@@QAEXABV1@@Z", 1)
    ARGENTRY("mfc140", "?InsertAt@CUIntArray@@QEAAX_JI0@Z", 3)
    ARGENTRY("mfc140", "?InsertAt@CUIntArray@@QAEX_JI0@Z", 3)
    ARGENTRY("mfc140u", "?InsertAt@CUIntArray@@QEAAX_JI0@Z", 3)
    ARGENTRY("mfc140u", "?InsertAt@CUIntArray@@QAEX_JI0@Z", 3)
    ARGENTRY("mfc140", "?InsertAt@CUIntArray@@QEAAX_JPEAV1@@Z", 2)
    ARGENTRY("mfc140", "?InsertAt@CUIntArray@@QAEX_JPAV1@@Z", 2)
    ARGENTRY("mfc140u", "?InsertAt@CUIntArray@@QEAAX_JPEAV1@@Z", 2)
    ARGENTRY("mfc140u", "?InsertAt@CUIntArray@@QAEX_JPAV1@@Z", 2)
    ARGENTRY("mfc140", "?RemoveAt@CUIntArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140", "?RemoveAt@CUIntArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140u", "?RemoveAt@CUIntArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140u", "?RemoveAt@CUIntArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140", "??ACUIntArray@@QEBAI_J@Z", 1)
    ARGENTRY("mfc140", "??ACUIntArray@@QBEI_J@Z", 1)
    ARGENTRY("mfc140u", "??ACUIntArray@@QEBAI_J@Z", 1)
    ARGENTRY("mfc140u", "??ACUIntArray@@QBEI_J@Z", 1)
    ARGENTRY("mfc140", "??ACUIntArray@@QEAAAEAI_J@Z", 1)
    ARGENTRY("mfc140", "??ACUIntArray@@QAEAAI_J@Z", 1)
    ARGENTRY("mfc140u", "??ACUIntArray@@QEAAAEAI_J@Z", 1)
    ARGENTRY("mfc140u", "??ACUIntArray@@QAEAAI_J@Z", 1)
    ARGENTRY("mfc140", "??0CPtrArray@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??0CPtrArray@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??0CPtrArray@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??0CPtrArray@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??1CPtrArray@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CPtrArray@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CPtrArray@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CPtrArray@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?GetSize@CPtrArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetSize@CPtrArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CPtrArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CPtrArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetCount@CPtrArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetCount@CPtrArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CPtrArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CPtrArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetUpperBound@CPtrArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetUpperBound@CPtrArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetUpperBound@CPtrArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetUpperBound@CPtrArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CPtrArray@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CPtrArray@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CPtrArray@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CPtrArray@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?SetSize@CPtrArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140", "?SetSize@CPtrArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140u", "?SetSize@CPtrArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140u", "?SetSize@CPtrArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140", "?FreeExtra@CPtrArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?FreeExtra@CPtrArray@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?FreeExtra@CPtrArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?FreeExtra@CPtrArray@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?RemoveAll@CPtrArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?RemoveAll@CPtrArray@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CPtrArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CPtrArray@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?GetAt@CPtrArray@@QEBAPEAX_J@Z", 1)
    ARGENTRY("mfc140", "?GetAt@CPtrArray@@QBEPAX_J@Z", 1)
    ARGENTRY("mfc140u", "?GetAt@CPtrArray@@QEBAPEAX_J@Z", 1)
    ARGENTRY("mfc140u", "?GetAt@CPtrArray@@QBEPAX_J@Z", 1)
    ARGENTRY("mfc140", "?SetAt@CPtrArray@@QEAAX_JPEAX@Z", 2)
    ARGENTRY("mfc140", "?SetAt@CPtrArray@@QAEX_JPAX@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CPtrArray@@QEAAX_JPEAX@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CPtrArray@@QAEX_JPAX@Z", 2)
    ARGENTRY("mfc140", "?ElementAt@CPtrArray@@QEAAAEAPEAX_J@Z", 1)
    ARGENTRY("mfc140", "?ElementAt@CPtrArray@@QAEAAPAX_J@Z", 1)
    ARGENTRY("mfc140u", "?ElementAt@CPtrArray@@QEAAAEAPEAX_J@Z", 1)
    ARGENTRY("mfc140u", "?ElementAt@CPtrArray@@QAEAAPAX_J@Z", 1)
    ARGENTRY("mfc140", "?GetData@CPtrArray@@QEBAPEAPEBXXZ", 0)
    ARGENTRY("mfc140", "?GetData@CPtrArray@@QBEPAPBXXZ", 0)
    ARGENTRY("mfc140u", "?GetData@CPtrArray@@QEBAPEAPEBXXZ", 0)
    ARGENTRY("mfc140u", "?GetData@CPtrArray@@QBEPAPBXXZ", 0)
    ARGENTRY("mfc140", "?GetData@CPtrArray@@QEAAPEAPEAXXZ", 0)
    ARGENTRY("mfc140", "?GetData@CPtrArray@@QAEPAPAXXZ", 0)
    ARGENTRY("mfc140u", "?GetData@CPtrArray@@QEAAPEAPEAXXZ", 0)
    ARGENTRY("mfc140u", "?GetData@CPtrArray@@QAEPAPAXXZ", 0)
    ARGENTRY("mfc140", "?SetAtGrow@CPtrArray@@QEAAX_JPEAX@Z", 2)
    ARGENTRY("mfc140", "?SetAtGrow@CPtrArray@@QAEX_JPAX@Z", 2)
    ARGENTRY("mfc140u", "?SetAtGrow@CPtrArray@@QEAAX_JPEAX@Z", 2)
    ARGENTRY("mfc140u", "?SetAtGrow@CPtrArray@@QAEX_JPAX@Z", 2)
    ARGENTRY("mfc140", "?Add@CPtrArray@@QEAA_JPEAX@Z", 1)
    ARGENTRY("mfc140", "?Add@CPtrArray@@QAE_JPAX@Z", 1)
    ARGENTRY("mfc140u", "?Add@CPtrArray@@QEAA_JPEAX@Z", 1)
    ARGENTRY("mfc140u", "?Add@CPtrArray@@QAE_JPAX@Z", 1)
    ARGENTRY("mfc140", "?Append@CPtrArray@@QEAA_JAEBV1@@Z", 1)
    ARGENTRY("mfc140", "?Append@CPtrArray@@QAE_JABV1@@Z", 1)
    ARGENTRY("mfc140u", "?Append@CPtrArray@@QEAA_JAEBV1@@Z", 1)
    ARGENTRY("mfc140u", "?Append@CPtrArray@@QAE_JABV1@@Z", 1)
    ARGENTRY("mfc140", "?Copy@CPtrArray@@QEAAXAEBV1@@Z", 1)
    ARGENTRY("mfc140", "?Copy@CPtrArray@@QAEXABV1@@Z", 1)
    ARGENTRY("mfc140u", "?Copy@CPtrArray@@QEAAXAEBV1@@Z", 1)
    ARGENTRY("mfc140u", "?Copy@CPtrArray@@QAEXABV1@@Z", 1)
    ARGENTRY("mfc140", "?InsertAt@CPtrArray@@QEAAX_JPEAX0@Z", 3)
    ARGENTRY("mfc140", "?InsertAt@CPtrArray@@QAEX_JPAX0@Z", 3)
    ARGENTRY("mfc140u", "?InsertAt@CPtrArray@@QEAAX_JPEAX0@Z", 3)
    ARGENTRY("mfc140u", "?InsertAt@CPtrArray@@QAEX_JPAX0@Z", 3)
    ARGENTRY("mfc140", "?InsertAt@CPtrArray@@QEAAX_JPEAV1@@Z", 2)
    ARGENTRY("mfc140", "?InsertAt@CPtrArray@@QAEX_JPAV1@@Z", 2)
    ARGENTRY("mfc140u", "?InsertAt@CPtrArray@@QEAAX_JPEAV1@@Z", 2)
    ARGENTRY("mfc140u", "?InsertAt@CPtrArray@@QAEX_JPAV1@@Z", 2)
    ARGENTRY("mfc140", "?RemoveAt@CPtrArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140", "?RemoveAt@CPtrArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140u", "?RemoveAt@CPtrArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140u", "?RemoveAt@CPtrArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140", "??ACPtrArray@@QEBAPEAX_J@Z", 1)
    ARGENTRY("mfc140", "??ACPtrArray@@QBEPAX_J@Z", 1)
    ARGENTRY("mfc140u", "??ACPtrArray@@QEBAPEAX_J@Z", 1)
    ARGENTRY("mfc140u", "??ACPtrArray@@QBEPAX_J@Z", 1)
    ARGENTRY("mfc140", "??ACPtrArray@@QEAAAEAPEAX_J@Z", 1)
    ARGENTRY("mfc140", "??ACPtrArray@@QAEAAPAX_J@Z", 1)
    ARGENTRY("mfc140u", "??ACPtrArray@@QEAAAEAPEAX_J@Z", 1)
    ARGENTRY("mfc140u", "??ACPtrArray@@QAEAAPAX_J@Z", 1)
    ARGENTRY("mfc140", "??0CObArray@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??0CObArray@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??0CObArray@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??0CObArray@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??1CObArray@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CObArray@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CObArray@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CObArray@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?GetSize@CObArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetSize@CObArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CObArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CObArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetCount@CObArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetCount@CObArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CObArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CObArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetUpperBound@CObArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetUpperBound@CObArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetUpperBound@CObArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetUpperBound@CObArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CObArray@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CObArray@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CObArray@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CObArray@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?SetSize@CObArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140", "?SetSize@CObArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140u", "?SetSize@CObArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140u", "?SetSize@CObArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140", "?FreeExtra@CObArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?FreeExtra@CObArray@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?FreeExtra@CObArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?FreeExtra@CObArray@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?RemoveAll@CObArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?RemoveAll@CObArray@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CObArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CObArray@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?GetAt@CObArray@@QEBAPEAVCObject@@_J@Z", 1)
    ARGENTRY("mfc140", "?GetAt@CObArray@@QBEPAVCObject@@_J@Z", 1)
    ARGENTRY("mfc140u", "?GetAt@CObArray@@QEBAPEAVCObject@@_J@Z", 1)
    ARGENTRY("mfc140u", "?GetAt@CObArray@@QBEPAVCObject@@_J@Z", 1)
    ARGENTRY("mfc140", "?SetAt@CObArray@@QEAAX_JPEAVCObject@@@Z", 2)
    ARGENTRY("mfc140", "?SetAt@CObArray@@QAEX_JPAVCObject@@@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CObArray@@QEAAX_JPEAVCObject@@@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CObArray@@QAEX_JPAVCObject@@@Z", 2)
    ARGENTRY("mfc140", "?ElementAt@CObArray@@QEAAAEAPEAVCObject@@_J@Z", 1)
    ARGENTRY("mfc140", "?ElementAt@CObArray@@QAEAAPAVCObject@@_J@Z", 1)
    ARGENTRY("mfc140u", "?ElementAt@CObArray@@QEAAAEAPEAVCObject@@_J@Z", 1)
    ARGENTRY("mfc140u", "?ElementAt@CObArray@@QAEAAPAVCObject@@_J@Z", 1)
    ARGENTRY("mfc140", "?GetData@CObArray@@QEBAPEAPEBVCObject@@XZ", 0)
    ARGENTRY("mfc140", "?GetData@CObArray@@QBEPAPBVCObject@@XZ", 0)
    ARGENTRY("mfc140u", "?GetData@CObArray@@QEBAPEAPEBVCObject@@XZ", 0)
    ARGENTRY("mfc140u", "?GetData@CObArray@@QBEPAPBVCObject@@XZ", 0)
    ARGENTRY("mfc140", "?GetData@CObArray@@QEAAPEAPEAVCObject@@XZ", 0)
    ARGENTRY("mfc140", "?GetData@CObArray@@QAEPAPAVCObject@@XZ", 0)
    ARGENTRY("mfc140u", "?GetData@CObArray@@QEAAPEAPEAVCObject@@XZ", 0)
    ARGENTRY("mfc140u", "?GetData@CObArray@@QAEPAPAVCObject@@XZ", 0)
    ARGENTRY("mfc140", "?SetAtGrow@CObArray@@QEAAX_JPEAVCObject@@@Z", 2)
    ARGENTRY("mfc140", "?SetAtGrow@CObArray@@QAEX_JPAVCObject@@@Z", 2)
    ARGENTRY("mfc140u", "?SetAtGrow@CObArray@@QEAAX_JPEAVCObject@@@Z", 2)
    ARGENTRY("mfc140u", "?SetAtGrow@CObArray@@QAEX_JPAVCObject@@@Z", 2)
    ARGENTRY("mfc140", "?Add@CObArray@@QEAA_JPEAVCObject@@@Z", 1)
    ARGENTRY("mfc140", "?Add@CObArray@@QAE_JPAVCObject@@@Z", 1)
    ARGENTRY("mfc140u", "?Add@CObArray@@QEAA_JPEAVCObject@@@Z", 1)
    ARGENTRY("mfc140u", "?Add@CObArray@@QAE_JPAVCObject@@@Z", 1)
    ARGENTRY("mfc140", "?Append@CObArray@@QEAA_JAEBV1@@Z", 1)
    ARGENTRY("mfc140", "?Append@CObArray@@QAE_JABV1@@Z", 1)
    ARGENTRY("mfc140u", "?Append@CObArray@@QEAA_JAEBV1@@Z", 1)
    ARGENTRY("mfc140u", "?Append@CObArray@@QAE_JABV1@@Z", 1)
    ARGENTRY("mfc140", "?Copy@CObArray@@QEAAXAEBV1@@Z", 1)
    ARGENTRY("mfc140", "?Copy@CObArray@@QAEXABV1@@Z", 1)
    ARGENTRY("mfc140u", "?Copy@CObArray@@QEAAXAEBV1@@Z", 1)
    ARGENTRY("mfc140u", "?Copy@CObArray@@QAEXABV1@@Z", 1)
    ARGENTRY("mfc140", "?InsertAt@CObArray@@QEAAX_JPEAVCObject@@0@Z", 3)
    ARGENTRY("mfc140", "?InsertAt@CObArray@@QAEX_JPAVCObject@@0@Z", 3)
    ARGENTRY("mfc140u", "?InsertAt@CObArray@@QEAAX_JPEAVCObject@@0@Z", 3)
    ARGENTRY("mfc140u", "?InsertAt@CObArray@@QAEX_JPAVCObject@@0@Z", 3)
    ARGENTRY("mfc140", "?InsertAt@CObArray@@QEAAX_JPEAV1@@Z", 2)
    ARGENTRY("mfc140", "?InsertAt@CObArray@@QAEX_JPAV1@@Z", 2)
    ARGENTRY("mfc140u", "?InsertAt@CObArray@@QEAAX_JPEAV1@@Z", 2)
    ARGENTRY("mfc140u", "?InsertAt@CObArray@@QAEX_JPAV1@@Z", 2)
    ARGENTRY("mfc140", "?RemoveAt@CObArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140", "?RemoveAt@CObArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140u", "?RemoveAt@CObArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140u", "?RemoveAt@CObArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140", "??ACObArray@@QEBAPEAVCObject@@_J@Z", 1)
    ARGENTRY("mfc140", "??ACObArray@@QBEPAVCObject@@_J@Z", 1)
    ARGENTRY("mfc140u", "??ACObArray@@QEBAPEAVCObject@@_J@Z", 1)
    ARGENTRY("mfc140u", "??ACObArray@@QBEPAVCObject@@_J@Z", 1)
    ARGENTRY("mfc140", "??ACObArray@@QEAAAEAPEAVCObject@@_J@Z", 1)
    ARGENTRY("mfc140", "??ACObArray@@QAEAAPAVCObject@@_J@Z", 1)
    ARGENTRY("mfc140u", "??ACObArray@@QEAAAEAPEAVCObject@@_J@Z", 1)
    ARGENTRY("mfc140u", "??ACObArray@@QAEAAPAVCObject@@_J@Z", 1)
    ARGENTRY("mfc140", "??0CStringArray@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??0CStringArray@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??0CStringArray@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??0CStringArray@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??1CStringArray@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CStringArray@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CStringArray@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CStringArray@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?GetSize@CStringArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetSize@CStringArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CStringArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CStringArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetCount@CStringArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetCount@CStringArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CStringArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CStringArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetUpperBound@CStringArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetUpperBound@CStringArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetUpperBound@CStringArray@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetUpperBound@CStringArray@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CStringArray@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CStringArray@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CStringArray@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CStringArray@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?SetSize@CStringArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140", "?SetSize@CStringArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140u", "?SetSize@CStringArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140u", "?SetSize@CStringArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140", "?FreeExtra@CStringArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?FreeExtra@CStringArray@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?FreeExtra@CStringArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?FreeExtra@CStringArray@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?RemoveAll@CStringArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?RemoveAll@CStringArray@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CStringArray@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CStringArray@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?GetAt@CStringArray@@QEBAAEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@_J@Z", 1)
    ARGENTRY("mfc140", "?GetAt@CStringArray@@QBEABV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@_J@Z", 1)
    ARGENTRY("mfc140u", "?GetAt@CStringArray@@QEBAAEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@_J@Z", 1)
    ARGENTRY("mfc140u", "?GetAt@CStringArray@@QBEABV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@_J@Z", 1)
    ARGENTRY("mfc140", "?SetAt@CStringArray@@QEAAX_JAEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 2)
    ARGENTRY("mfc140", "?SetAt@CStringArray@@QAEX_JABV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CStringArray@@QEAAX_JAEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CStringArray@@QAEX_JABV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 2)
    ARGENTRY("mfc140", "?ElementAt@CStringArray@@QEAAAEAV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@_J@Z", 1)
    ARGENTRY("mfc140", "?ElementAt@CStringArray@@QAEAAV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@_J@Z", 1)
    ARGENTRY("mfc140u", "?ElementAt@CStringArray@@QEAAAEAV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@_J@Z", 1)
    ARGENTRY("mfc140u", "?ElementAt@CStringArray@@QAEAAV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@_J@Z", 1)
    ARGENTRY("mfc140", "?GetData@CStringArray@@QEBAPEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140", "?GetData@CStringArray@@QBEPBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140u", "?GetData@CStringArray@@QEBAPEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140u", "?GetData@CStringArray@@QBEPBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140", "?GetData@CStringArray@@QEAAPEAV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140", "?GetData@CStringArray@@QAEPAV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140u", "?GetData@CStringArray@@QEAAPEAV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140u", "?GetData@CStringArray@@QAEPAV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140", "?SetAtGrow@CStringArray@@QEAAX_JAEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 2)
    ARGENTRY("mfc140", "?SetAtGrow@CStringArray@@QAEX_JABV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 2)
    ARGENTRY("mfc140u", "?SetAtGrow@CStringArray@@QEAAX_JAEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 2)
    ARGENTRY("mfc140u", "?SetAtGrow@CStringArray@@QAEX_JABV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 2)
    ARGENTRY("mfc140", "?Add@CStringArray@@QEAA_JAEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140", "?Add@CStringArray@@QAE_JABV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140u", "?Add@CStringArray@@QEAA_JAEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140u", "?Add@CStringArray@@QAE_JABV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140", "?Append@CStringArray@@QEAA_JAEBV1@@Z", 1)
    ARGENTRY("mfc140", "?Append@CStringArray@@QAE_JABV1@@Z", 1)
    ARGENTRY("mfc140u", "?Append@CStringArray@@QEAA_JAEBV1@@Z", 1)
    ARGENTRY("mfc140u", "?Append@CStringArray@@QAE_JABV1@@Z", 1)
    ARGENTRY("mfc140", "?Copy@CStringArray@@QEAAXAEBV1@@Z", 1)
    ARGENTRY("mfc140", "?Copy@CStringArray@@QAEXABV1@@Z", 1)
    ARGENTRY("mfc140u", "?Copy@CStringArray@@QEAAXAEBV1@@Z", 1)
    ARGENTRY("mfc140u", "?Copy@CStringArray@@QAEXABV1@@Z", 1)
    ARGENTRY("mfc140", "?InsertAt@CStringArray@@QEAAX_JAEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@0@Z", 3)
    ARGENTRY("mfc140", "?InsertAt@CStringArray@@QAEX_JABV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@0@Z", 3)
    ARGENTRY("mfc140u", "?InsertAt@CStringArray@@QEAAX_JAEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@0@Z", 3)
    ARGENTRY("mfc140u", "?InsertAt@CStringArray@@QAEX_JABV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@0@Z", 3)
    ARGENTRY("mfc140", "?InsertAt@CStringArray@@QEAAX_JPEAV1@@Z", 2)
    ARGENTRY("mfc140", "?InsertAt@CStringArray@@QAEX_JPAV1@@Z", 2)
    ARGENTRY("mfc140u", "?InsertAt@CStringArray@@QEAAX_JPEAV1@@Z", 2)
    ARGENTRY("mfc140u", "?InsertAt@CStringArray@@QAEX_JPAV1@@Z", 2)
    ARGENTRY("mfc140", "?RemoveAt@CStringArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140", "?RemoveAt@CStringArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140u", "?RemoveAt@CStringArray@@QEAAX_J0@Z", 2)
    ARGENTRY("mfc140u", "?RemoveAt@CStringArray@@QAEX_J0@Z", 2)
    ARGENTRY("mfc140", "??ACStringArray@@QEBAAEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@_J@Z", 1)
    ARGENTRY("mfc140", "??ACStringArray@@QBEABV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@_J@Z", 1)
    ARGENTRY("mfc140u", "??ACStringArray@@QEBAAEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@_J@Z", 1)
    ARGENTRY("mfc140u", "??ACStringArray@@QBEABV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@_J@Z", 1)
    ARGENTRY("mfc140", "??ACStringArray@@QEAAAEAV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@_J@Z", 1)
    ARGENTRY("mfc140", "??ACStringArray@@QAEAAV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@_J@Z", 1)
    ARGENTRY("mfc140u", "??ACStringArray@@QEAAAEAV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@_J@Z", 1)
    ARGENTRY("mfc140u", "??ACStringArray@@QAEAAV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@_J@Z", 1)
    ARGENTRY("mfc140", "??0CStringList@@QEAA@_J@Z", 1)
    ARGENTRY("mfc140", "??0CStringList@@QAE@_J@Z", 1)
    ARGENTRY("mfc140u", "??0CStringList@@QEAA@_J@Z", 1)
    ARGENTRY("mfc140u", "??0CStringList@@QAE@_J@Z", 1)
    ARGENTRY("mfc140", "??1CStringList@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CStringList@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CStringList@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CStringList@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?GetCount@CStringList@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetCount@CStringList@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CStringList@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CStringList@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetSize@CStringList@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetSize@CStringList@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CStringList@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CStringList@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CStringList@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CStringList@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CStringList@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CStringList@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?GetHead@CStringList@@QEBAAEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140", "?GetHead@CStringList@@QBEABV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140u", "?GetHead@CStringList@@QEBAAEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140u", "?GetHead@CStringList@@QBEABV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140", "?GetTail@CStringList@@QEBAAEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140", "?GetTail@CStringList@@QBEABV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140u", "?GetTail@CStringList@@QEBAAEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140u", "?GetTail@CStringList@@QBEABV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140", "?RemoveHead@CStringList@@QEAA?AV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140", "?RemoveHead@CStringList@@QAE?AV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140u", "?RemoveHead@CStringList@@QEAA?AV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140u", "?RemoveHead@CStringList@@QAE?AV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140", "?RemoveTail@CStringList@@QEAA?AV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140", "?RemoveTail@CStringList@@QAE?AV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140u", "?RemoveTail@CStringList@@QEAA?AV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140u", "?RemoveTail@CStringList@@QAE?AV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140", "?AddHead@CStringList@@QEAAPEAU__POSITION@@AEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140", "?AddHead@CStringList@@QAEPAU__POSITION@@ABV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140u", "?AddHead@CStringList@@QEAAPEAU__POSITION@@AEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140u", "?AddHead@CStringList@@QAEPAU__POSITION@@ABV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140", "?AddTail@CStringList@@QEAAPEAU__POSITION@@AEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140", "?AddTail@CStringList@@QAEPAU__POSITION@@ABV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140u", "?AddTail@CStringList@@QEAAPEAU__POSITION@@AEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140u", "?AddTail@CStringList@@QAEPAU__POSITION@@ABV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140", "?AddHead@CStringList@@QEAAXPEAV1@@Z", 1)
    ARGENTRY("mfc140", "?AddHead@CStringList@@QAEXPAV1@@Z", 1)
    ARGENTRY("mfc140u", "?AddHead@CStringList@@QEAAXPEAV1@@Z", 1)
    ARGENTRY("mfc140u", "?AddHead@CStringList@@QAEXPAV1@@Z", 1)
    ARGENTRY("mfc140", "?AddTail@CStringList@@QEAAXPEAV1@@Z", 1)
    ARGENTRY("mfc140", "?AddTail@CStringList@@QAEXPAV1@@Z", 1)
    ARGENTRY("mfc140u", "?AddTail@CStringList@@QEAAXPEAV1@@Z", 1)
    ARGENTRY("mfc140u", "?AddTail@CStringList@@QAEXPAV1@@Z", 1)
    ARGENTRY("mfc140", "?RemoveAll@CStringList@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?RemoveAll@CStringList@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CStringList@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CStringList@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?GetNext@CStringList@@QEBAAEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@AEAPEAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140", "?GetNext@CStringList@@QBEABV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@AAPAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140u", "?GetNext@CStringList@@QEBAAEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@AEAPEAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140u", "?GetNext@CStringList@@QBEABV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@AAPAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140", "?GetPrev@CStringList@@QEBAAEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@AEAPEAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140", "?GetPrev@CStringList@@QBEABV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@AAPAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140u", "?GetPrev@CStringList@@QEBAAEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@AEAPEAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140u", "?GetPrev@CStringList@@QBEABV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@AAPAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140", "?GetAt@CStringList@@QEBAAEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@PEAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140", "?GetAt@CStringList@@QBEABV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@PAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140u", "?GetAt@CStringList@@QEBAAEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@PEAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140u", "?GetAt@CStringList@@QBEABV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@PAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140", "?SetAt@CStringList@@QEAAXPEAU__POSITION@@AEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 2)
    ARGENTRY("mfc140", "?SetAt@CStringList@@QAEXPAU__POSITION@@ABV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CStringList@@QEAAXPEAU__POSITION@@AEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CStringList@@QAEXPAU__POSITION@@ABV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 2)
    ARGENTRY("mfc140", "?RemoveAt@CStringList@@QEAAXPEAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140", "?RemoveAt@CStringList@@QAEXPAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140u", "?RemoveAt@CStringList@@QEAAXPEAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140u", "?RemoveAt@CStringList@@QAEXPAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140", "?InsertBefore@CStringList@@QEAAPEAU__POSITION@@PEAU2@AEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 2)
    ARGENTRY("mfc140", "?InsertBefore@CStringList@@QAEPAU__POSITION@@PAU2@ABV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 2)
    ARGENTRY("mfc140u", "?InsertBefore@CStringList@@QEAAPEAU__POSITION@@PEAU2@AEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 2)
    ARGENTRY("mfc140u", "?InsertBefore@CStringList@@QAEPAU__POSITION@@PAU2@ABV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 2)
    ARGENTRY("mfc140", "?InsertAfter@CStringList@@QEAAPEAU__POSITION@@PEAU2@AEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 2)
    ARGENTRY("mfc140", "?InsertAfter@CStringList@@QAEPAU__POSITION@@PAU2@ABV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 2)
    ARGENTRY("mfc140u", "?InsertAfter@CStringList@@QEAAPEAU__POSITION@@PEAU2@AEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 2)
    ARGENTRY("mfc140u", "?InsertAfter@CStringList@@QAEPAU__POSITION@@PAU2@ABV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 2)
    ARGENTRY("mfc140", "?Find@CStringList@@QEBAPEAU__POSITION@@AEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@PEAU2@@Z", 2)
    ARGENTRY("mfc140", "?Find@CStringList@@QBEPAU__POSITION@@ABV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@PAU2@@Z", 2)
    ARGENTRY("mfc140u", "?Find@CStringList@@QEBAPEAU__POSITION@@AEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@PEAU2@@Z", 2)
    ARGENTRY("mfc140u", "?Find@CStringList@@QBEPAU__POSITION@@ABV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@PAU2@@Z", 2)
    ARGENTRY("mfc140", "?FindIndex@CStringList@@QEBAPEAU__POSITION@@_J@Z", 1)
    ARGENTRY("mfc140", "?FindIndex@CStringList@@QBEPAU__POSITION@@_J@Z", 1)
    ARGENTRY("mfc140u", "?FindIndex@CStringList@@QEBAPEAU__POSITION@@_J@Z", 1)
    ARGENTRY("mfc140u", "?FindIndex@CStringList@@QBEPAU__POSITION@@_J@Z", 1)
    ARGENTRY("mfc140", "??0CPtrList@@QEAA@_J@Z", 1)
    ARGENTRY("mfc140", "??0CPtrList@@QAE@_J@Z", 1)
    ARGENTRY("mfc140u", "??0CPtrList@@QEAA@_J@Z", 1)
    ARGENTRY("mfc140u", "??0CPtrList@@QAE@_J@Z", 1)
    ARGENTRY("mfc140", "??1CPtrList@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CPtrList@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CPtrList@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CPtrList@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?GetCount@CPtrList@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetCount@CPtrList@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CPtrList@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CPtrList@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetSize@CPtrList@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetSize@CPtrList@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CPtrList@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CPtrList@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CPtrList@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CPtrList@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CPtrList@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CPtrList@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?GetHead@CPtrList@@QEBAPEAXXZ", 0)
    ARGENTRY("mfc140", "?GetHead@CPtrList@@QBEPAXXZ", 0)
    ARGENTRY("mfc140u", "?GetHead@CPtrList@@QEBAPEAXXZ", 0)
    ARGENTRY("mfc140u", "?GetHead@CPtrList@@QBEPAXXZ", 0)
    ARGENTRY("mfc140", "?GetTail@CPtrList@@QEBAPEAXXZ", 0)
    ARGENTRY("mfc140", "?GetTail@CPtrList@@QBEPAXXZ", 0)
    ARGENTRY("mfc140u", "?GetTail@CPtrList@@QEBAPEAXXZ", 0)
    ARGENTRY("mfc140u", "?GetTail@CPtrList@@QBEPAXXZ", 0)
    ARGENTRY("mfc140", "?RemoveHead@CPtrList@@QEAAPEAXXZ", 0)
    ARGENTRY("mfc140", "?RemoveHead@CPtrList@@QAEPAXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveHead@CPtrList@@QEAAPEAXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveHead@CPtrList@@QAEPAXXZ", 0)
    ARGENTRY("mfc140", "?RemoveTail@CPtrList@@QEAAPEAXXZ", 0)
    ARGENTRY("mfc140", "?RemoveTail@CPtrList@@QAEPAXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveTail@CPtrList@@QEAAPEAXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveTail@CPtrList@@QAEPAXXZ", 0)
    ARGENTRY("mfc140", "?AddHead@CPtrList@@QEAAPEAU__POSITION@@PEAX@Z", 1)
    ARGENTRY("mfc140", "?AddHead@CPtrList@@QAEPAU__POSITION@@PAX@Z", 1)
    ARGENTRY("mfc140u", "?AddHead@CPtrList@@QEAAPEAU__POSITION@@PEAX@Z", 1)
    ARGENTRY("mfc140u", "?AddHead@CPtrList@@QAEPAU__POSITION@@PAX@Z", 1)
    ARGENTRY("mfc140", "?AddTail@CPtrList@@QEAAPEAU__POSITION@@PEAX@Z", 1)
    ARGENTRY("mfc140", "?AddTail@CPtrList@@QAEPAU__POSITION@@PAX@Z", 1)
    ARGENTRY("mfc140u", "?AddTail@CPtrList@@QEAAPEAU__POSITION@@PEAX@Z", 1)
    ARGENTRY("mfc140u", "?AddTail@CPtrList@@QAEPAU__POSITION@@PAX@Z", 1)
    ARGENTRY("mfc140", "?AddHead@CPtrList@@QEAAXPEAV1@@Z", 1)
    ARGENTRY("mfc140", "?AddHead@CPtrList@@QAEXPAV1@@Z", 1)
    ARGENTRY("mfc140u", "?AddHead@CPtrList@@QEAAXPEAV1@@Z", 1)
    ARGENTRY("mfc140u", "?AddHead@CPtrList@@QAEXPAV1@@Z", 1)
    ARGENTRY("mfc140", "?AddTail@CPtrList@@QEAAXPEAV1@@Z", 1)
    ARGENTRY("mfc140", "?AddTail@CPtrList@@QAEXPAV1@@Z", 1)
    ARGENTRY("mfc140u", "?AddTail@CPtrList@@QEAAXPEAV1@@Z", 1)
    ARGENTRY("mfc140u", "?AddTail@CPtrList@@QAEXPAV1@@Z", 1)
    ARGENTRY("mfc140", "?RemoveAll@CPtrList@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?RemoveAll@CPtrList@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CPtrList@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CPtrList@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?GetNext@CPtrList@@QEBAPEAXAEAPEAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140", "?GetNext@CPtrList@@QBEPAXAAPAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140u", "?GetNext@CPtrList@@QEBAPEAXAEAPEAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140u", "?GetNext@CPtrList@@QBEPAXAAPAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140", "?GetPrev@CPtrList@@QEBAPEAXAEAPEAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140", "?GetPrev@CPtrList@@QBEPAXAAPAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140u", "?GetPrev@CPtrList@@QEBAPEAXAEAPEAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140u", "?GetPrev@CPtrList@@QBEPAXAAPAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140", "?GetAt@CPtrList@@QEBAPEAXPEAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140", "?GetAt@CPtrList@@QBEPAXPAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140u", "?GetAt@CPtrList@@QEBAPEAXPEAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140u", "?GetAt@CPtrList@@QBEPAXPAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140", "?SetAt@CPtrList@@QEAAXPEAU__POSITION@@PEAX@Z", 2)
    ARGENTRY("mfc140", "?SetAt@CPtrList@@QAEXPAU__POSITION@@PAX@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CPtrList@@QEAAXPEAU__POSITION@@PEAX@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CPtrList@@QAEXPAU__POSITION@@PAX@Z", 2)
    ARGENTRY("mfc140", "?RemoveAt@CPtrList@@QEAAXPEAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140", "?RemoveAt@CPtrList@@QAEXPAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140u", "?RemoveAt@CPtrList@@QEAAXPEAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140u", "?RemoveAt@CPtrList@@QAEXPAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140", "?InsertBefore@CPtrList@@QEAAPEAU__POSITION@@PEAU2@PEAX@Z", 2)
    ARGENTRY("mfc140", "?InsertBefore@CPtrList@@QAEPAU__POSITION@@PAU2@PAX@Z", 2)
    ARGENTRY("mfc140u", "?InsertBefore@CPtrList@@QEAAPEAU__POSITION@@PEAU2@PEAX@Z", 2)
    ARGENTRY("mfc140u", "?InsertBefore@CPtrList@@QAEPAU__POSITION@@PAU2@PAX@Z", 2)
    ARGENTRY("mfc140", "?InsertAfter@CPtrList@@QEAAPEAU__POSITION@@PEAU2@PEAX@Z", 2)
    ARGENTRY("mfc140", "?InsertAfter@CPtrList@@QAEPAU__POSITION@@PAU2@PAX@Z", 2)
    ARGENTRY("mfc140u", "?InsertAfter@CPtrList@@QEAAPEAU__POSITION@@PEAU2@PEAX@Z", 2)
    ARGENTRY("mfc140u", "?InsertAfter@CPtrList@@QAEPAU__POSITION@@PAU2@PAX@Z", 2)
    ARGENTRY("mfc140", "?Find@CPtrList@@QEBAPEAU__POSITION@@PEAXPEAU2@@Z", 2)
    ARGENTRY("mfc140", "?Find@CPtrList@@QBEPAU__POSITION@@PAXPAU2@@Z", 2)
    ARGENTRY("mfc140u", "?Find@CPtrList@@QEBAPEAU__POSITION@@PEAXPEAU2@@Z", 2)
    ARGENTRY("mfc140u", "?Find@CPtrList@@QBEPAU__POSITION@@PAXPAU2@@Z", 2)
    ARGENTRY("mfc140", "?FindIndex@CPtrList@@QEBAPEAU__POSITION@@_J@Z", 1)
    ARGENTRY("mfc140", "?FindIndex@CPtrList@@QBEPAU__POSITION@@_J@Z", 1)
    ARGENTRY("mfc140u", "?FindIndex@CPtrList@@QEBAPEAU__POSITION@@_J@Z", 1)
    ARGENTRY("mfc140u", "?FindIndex@CPtrList@@QBEPAU__POSITION@@_J@Z", 1)
    ARGENTRY("mfc140", "??0CObList@@QEAA@_J@Z", 1)
    ARGENTRY("mfc140", "??0CObList@@QAE@_J@Z", 1)
    ARGENTRY("mfc140u", "??0CObList@@QEAA@_J@Z", 1)
    ARGENTRY("mfc140u", "??0CObList@@QAE@_J@Z", 1)
    ARGENTRY("mfc140", "??1CObList@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CObList@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CObList@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CObList@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?GetCount@CObList@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetCount@CObList@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CObList@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CObList@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetSize@CObList@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetSize@CObList@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CObList@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CObList@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CObList@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CObList@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CObList@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CObList@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?GetHead@CObList@@QEBAPEAVCObject@@XZ", 0)
    ARGENTRY("mfc140", "?GetHead@CObList@@QBEPAVCObject@@XZ", 0)
    ARGENTRY("mfc140u", "?GetHead@CObList@@QEBAPEAVCObject@@XZ", 0)
    ARGENTRY("mfc140u", "?GetHead@CObList@@QBEPAVCObject@@XZ", 0)
    ARGENTRY("mfc140", "?GetTail@CObList@@QEBAPEAVCObject@@XZ", 0)
    ARGENTRY("mfc140", "?GetTail@CObList@@QBEPAVCObject@@XZ", 0)
    ARGENTRY("mfc140u", "?GetTail@CObList@@QEBAPEAVCObject@@XZ", 0)
    ARGENTRY("mfc140u", "?GetTail@CObList@@QBEPAVCObject@@XZ", 0)
    ARGENTRY("mfc140", "?RemoveHead@CObList@@QEAAPEAVCObject@@XZ", 0)
    ARGENTRY("mfc140", "?RemoveHead@CObList@@QAEPAVCObject@@XZ", 0)
    ARGENTRY("mfc140u", "?RemoveHead@CObList@@QEAAPEAVCObject@@XZ", 0)
    ARGENTRY("mfc140u", "?RemoveHead@CObList@@QAEPAVCObject@@XZ", 0)
    ARGENTRY("mfc140", "?RemoveTail@CObList@@QEAAPEAVCObject@@XZ", 0)
    ARGENTRY("mfc140", "?RemoveTail@CObList@@QAEPAVCObject@@XZ", 0)
    ARGENTRY("mfc140u", "?RemoveTail@CObList@@QEAAPEAVCObject@@XZ", 0)
    ARGENTRY("mfc140u", "?RemoveTail@CObList@@QAEPAVCObject@@XZ", 0)
    ARGENTRY("mfc140", "?AddHead@CObList@@QEAAPEAU__POSITION@@PEAVCObject@@@Z", 1)
    ARGENTRY("mfc140", "?AddHead@CObList@@QAEPAU__POSITION@@PAVCObject@@@Z", 1)
    ARGENTRY("mfc140u", "?AddHead@CObList@@QEAAPEAU__POSITION@@PEAVCObject@@@Z", 1)
    ARGENTRY("mfc140u", "?AddHead@CObList@@QAEPAU__POSITION@@PAVCObject@@@Z", 1)
    ARGENTRY("mfc140", "?AddTail@CObList@@QEAAPEAU__POSITION@@PEAVCObject@@@Z", 1)
    ARGENTRY("mfc140", "?AddTail@CObList@@QAEPAU__POSITION@@PAVCObject@@@Z", 1)
    ARGENTRY("mfc140u", "?AddTail@CObList@@QEAAPEAU__POSITION@@PEAVCObject@@@Z", 1)
    ARGENTRY("mfc140u", "?AddTail@CObList@@QAEPAU__POSITION@@PAVCObject@@@Z", 1)
    ARGENTRY("mfc140", "?AddHead@CObList@@QEAAXPEAV1@@Z", 1)
    ARGENTRY("mfc140", "?AddHead@CObList@@QAEXPAV1@@Z", 1)
    ARGENTRY("mfc140u", "?AddHead@CObList@@QEAAXPEAV1@@Z", 1)
    ARGENTRY("mfc140u", "?AddHead@CObList@@QAEXPAV1@@Z", 1)
    ARGENTRY("mfc140", "?AddTail@CObList@@QEAAXPEAV1@@Z", 1)
    ARGENTRY("mfc140", "?AddTail@CObList@@QAEXPAV1@@Z", 1)
    ARGENTRY("mfc140u", "?AddTail@CObList@@QEAAXPEAV1@@Z", 1)
    ARGENTRY("mfc140u", "?AddTail@CObList@@QAEXPAV1@@Z", 1)
    ARGENTRY("mfc140", "?RemoveAll@CObList@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?RemoveAll@CObList@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CObList@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CObList@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?GetNext@CObList@@QEBAPEAVCObject@@AEAPEAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140", "?GetNext@CObList@@QBEPAVCObject@@AAPAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140u", "?GetNext@CObList@@QEBAPEAVCObject@@AEAPEAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140u", "?GetNext@CObList@@QBEPAVCObject@@AAPAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140", "?GetPrev@CObList@@QEBAPEAVCObject@@AEAPEAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140", "?GetPrev@CObList@@QBEPAVCObject@@AAPAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140u", "?GetPrev@CObList@@QEBAPEAVCObject@@AEAPEAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140u", "?GetPrev@CObList@@QBEPAVCObject@@AAPAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140", "?GetAt@CObList@@QEBAPEAVCObject@@PEAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140", "?GetAt@CObList@@QBEPAVCObject@@PAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140u", "?GetAt@CObList@@QEBAPEAVCObject@@PEAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140u", "?GetAt@CObList@@QBEPAVCObject@@PAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140", "?SetAt@CObList@@QEAAXPEAU__POSITION@@PEAVCObject@@@Z", 2)
    ARGENTRY("mfc140", "?SetAt@CObList@@QAEXPAU__POSITION@@PAVCObject@@@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CObList@@QEAAXPEAU__POSITION@@PEAVCObject@@@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CObList@@QAEXPAU__POSITION@@PAVCObject@@@Z", 2)
    ARGENTRY("mfc140", "?RemoveAt@CObList@@QEAAXPEAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140", "?RemoveAt@CObList@@QAEXPAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140u", "?RemoveAt@CObList@@QEAAXPEAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140u", "?RemoveAt@CObList@@QAEXPAU__POSITION@@@Z", 1)
    ARGENTRY("mfc140", "?InsertBefore@CObList@@QEAAPEAU__POSITION@@PEAU2@PEAVCObject@@@Z", 2)
    ARGENTRY("mfc140", "?InsertBefore@CObList@@QAEPAU__POSITION@@PAU2@PAVCObject@@@Z", 2)
    ARGENTRY("mfc140u", "?InsertBefore@CObList@@QEAAPEAU__POSITION@@PEAU2@PEAVCObject@@@Z", 2)
    ARGENTRY("mfc140u", "?InsertBefore@CObList@@QAEPAU__POSITION@@PAU2@PAVCObject@@@Z", 2)
    ARGENTRY("mfc140", "?InsertAfter@CObList@@QEAAPEAU__POSITION@@PEAU2@PEAVCObject@@@Z", 2)
    ARGENTRY("mfc140", "?InsertAfter@CObList@@QAEPAU__POSITION@@PAU2@PAVCObject@@@Z", 2)
    ARGENTRY("mfc140u", "?InsertAfter@CObList@@QEAAPEAU__POSITION@@PEAU2@PEAVCObject@@@Z", 2)
    ARGENTRY("mfc140u", "?InsertAfter@CObList@@QAEPAU__POSITION@@PAU2@PAVCObject@@@Z", 2)
    ARGENTRY("mfc140", "?Find@CObList@@QEBAPEAU__POSITION@@PEAVCObject@@PEAU2@@Z", 2)
    ARGENTRY("mfc140", "?Find@CObList@@QBEPAU__POSITION@@PAVCObject@@PAU2@@Z", 2)
    ARGENTRY("mfc140u", "?Find@CObList@@QEBAPEAU__POSITION@@PEAVCObject@@PEAU2@@Z", 2)
    ARGENTRY("mfc140u", "?Find@CObList@@QBEPAU__POSITION@@PAVCObject@@PAU2@@Z", 2)
    ARGENTRY("mfc140", "?FindIndex@CObList@@QEBAPEAU__POSITION@@_J@Z", 1)
    ARGENTRY("mfc140", "?FindIndex@CObList@@QBEPAU__POSITION@@_J@Z", 1)
    ARGENTRY("mfc140u", "?FindIndex@CObList@@QEBAPEAU__POSITION@@_J@Z", 1)
    ARGENTRY("mfc140u", "?FindIndex@CObList@@QBEPAU__POSITION@@_J@Z", 1)
    ARGENTRY("mfc140", "??0CMapStringToString@@QEAA@_J@Z", 1)
    ARGENTRY("mfc140", "??0CMapStringToString@@QAE@_J@Z", 1)
    ARGENTRY("mfc140u", "??0CMapStringToString@@QEAA@_J@Z", 1)
    ARGENTRY("mfc140u", "??0CMapStringToString@@QAE@_J@Z", 1)
    ARGENTRY("mfc140", "??1CMapStringToString@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CMapStringToString@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CMapStringToString@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CMapStringToString@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?GetCount@CMapStringToString@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetCount@CMapStringToString@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CMapStringToString@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CMapStringToString@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetSize@CMapStringToString@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetSize@CMapStringToString@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CMapStringToString@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CMapStringToString@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CMapStringToString@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CMapStringToString@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CMapStringToString@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CMapStringToString@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?Lookup@CMapStringToString@@QEBAHAEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@AEAV23@@Z", 2)
    ARGENTRY("mfc140", "?Lookup@CMapStringToString@@QBEHABV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@AAV23@@Z", 2)
    ARGENTRY("mfc140u", "?Lookup@CMapStringToString@@QEBAHAEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@AEAV23@@Z", 2)
    ARGENTRY("mfc140u", "?Lookup@CMapStringToString@@QBEHABV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@AAV23@@Z", 2)
    ARGENTRY("mfc140", "??ACMapStringToString@@QEAAAEAV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@AEBV12@@Z", 1)
    ARGENTRY("mfc140", "??ACMapStringToString@@QAEAAV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@ABV12@@Z", 1)
    ARGENTRY("mfc140u", "??ACMapStringToString@@QEAAAEAV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@AEBV12@@Z", 1)
    ARGENTRY("mfc140u", "??ACMapStringToString@@QAEAAV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@ABV12@@Z", 1)
    ARGENTRY("mfc140", "?SetAt@CMapStringToString@@QEAAXAEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@0@Z", 2)
    ARGENTRY("mfc140", "?SetAt@CMapStringToString@@QAEXABV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@0@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CMapStringToString@@QEAAXAEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@0@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CMapStringToString@@QAEXABV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@0@Z", 2)
    ARGENTRY("mfc140", "?RemoveKey@CMapStringToString@@QEAAHAEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140", "?RemoveKey@CMapStringToString@@QAEHABV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140u", "?RemoveKey@CMapStringToString@@QEAAHAEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140u", "?RemoveKey@CMapStringToString@@QAEHABV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140", "?RemoveAll@CMapStringToString@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?RemoveAll@CMapStringToString@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CMapStringToString@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CMapStringToString@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?GetStartPosition@CMapStringToString@@QEBAPEAU__POSITION@@XZ", 0)
    ARGENTRY("mfc140", "?GetStartPosition@CMapStringToString@@QBEPAU__POSITION@@XZ", 0)
    ARGENTRY("mfc140u", "?GetStartPosition@CMapStringToString@@QEBAPEAU__POSITION@@XZ", 0)
    ARGENTRY("mfc140u", "?GetStartPosition@CMapStringToString@@QBEPAU__POSITION@@XZ", 0)
    ARGENTRY("mfc140", "?GetNextAssoc@CMapStringToString@@QEBAXAEAPEAU__POSITION@@AEAV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@1@Z", 3)
    ARGENTRY("mfc140", "?GetNextAssoc@CMapStringToString@@QBEXAAPAU__POSITION@@AAV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@1@Z", 3)
    ARGENTRY("mfc140u", "?GetNextAssoc@CMapStringToString@@QEBAXAEAPEAU__POSITION@@AEAV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@1@Z", 3)
    ARGENTRY("mfc140u", "?GetNextAssoc@CMapStringToString@@QBEXAAPAU__POSITION@@AAV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@1@Z", 3)
    ARGENTRY("mfc140", "?GetHashTableSize@CMapStringToString@@QEBAIXZ", 0)
    ARGENTRY("mfc140", "?GetHashTableSize@CMapStringToString@@QBEIXZ", 0)
    ARGENTRY("mfc140u", "?GetHashTableSize@CMapStringToString@@QEBAIXZ", 0)
    ARGENTRY("mfc140u", "?GetHashTableSize@CMapStringToString@@QBEIXZ", 0)
    ARGENTRY("mfc140", "?InitHashTable@CMapStringToString@@QEAAXIH@Z", 2)
    ARGENTRY("mfc140", "?InitHashTable@CMapStringToString@@QAEXIH@Z", 2)
    ARGENTRY("mfc140u", "?InitHashTable@CMapStringToString@@QEAAXIH@Z", 2)
    ARGENTRY("mfc140u", "?InitHashTable@CMapStringToString@@QAEXIH@Z", 2)
    ARGENTRY("mfc140", "??0CMapStringToPtr@@QEAA@_J@Z", 1)
    ARGENTRY("mfc140", "??0CMapStringToPtr@@QAE@_J@Z", 1)
    ARGENTRY("mfc140u", "??0CMapStringToPtr@@QEAA@_J@Z", 1)
    ARGENTRY("mfc140u", "??0CMapStringToPtr@@QAE@_J@Z", 1)
    ARGENTRY("mfc140", "??1CMapStringToPtr@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CMapStringToPtr@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CMapStringToPtr@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CMapStringToPtr@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?GetCount@CMapStringToPtr@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetCount@CMapStringToPtr@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CMapStringToPtr@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CMapStringToPtr@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetSize@CMapStringToPtr@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetSize@CMapStringToPtr@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CMapStringToPtr@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CMapStringToPtr@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CMapStringToPtr@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CMapStringToPtr@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CMapStringToPtr@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CMapStringToPtr@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?Lookup@CMapStringToPtr@@QEBAHAEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@AEAPEAX@Z", 2)
    ARGENTRY("mfc140", "?Lookup@CMapStringToPtr@@QBEHABV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@AAPAX@Z", 2)
    ARGENTRY("mfc140u", "?Lookup@CMapStringToPtr@@QEBAHAEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@AEAPEAX@Z", 2)
    ARGENTRY("mfc140u", "?Lookup@CMapStringToPtr@@QBEHABV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@AAPAX@Z", 2)
    ARGENTRY("mfc140", "??ACMapStringToPtr@@QEAAAEAPEAXAEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140", "??ACMapStringToPtr@@QAEAAPAXABV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140u", "??ACMapStringToPtr@@QEAAAEAPEAXAEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140u", "??ACMapStringToPtr@@QAEAAPAXABV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140", "?SetAt@CMapStringToPtr@@QEAAXAEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@PEAX@Z", 2)
    ARGENTRY("mfc140", "?SetAt@CMapStringToPtr@@QAEXABV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@PAX@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CMapStringToPtr@@QEAAXAEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@PEAX@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CMapStringToPtr@@QAEXABV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@PAX@Z", 2)
    ARGENTRY("mfc140", "?RemoveKey@CMapStringToPtr@@QEAAHAEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140", "?RemoveKey@CMapStringToPtr@@QAEHABV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140u", "?RemoveKey@CMapStringToPtr@@QEAAHAEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140u", "?RemoveKey@CMapStringToPtr@@QAEHABV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140", "?RemoveAll@CMapStringToPtr@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?RemoveAll@CMapStringToPtr@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CMapStringToPtr@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CMapStringToPtr@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?GetStartPosition@CMapStringToPtr@@QEBAPEAU__POSITION@@XZ", 0)
    ARGENTRY("mfc140", "?GetStartPosition@CMapStringToPtr@@QBEPAU__POSITION@@XZ", 0)
    ARGENTRY("mfc140u", "?GetStartPosition@CMapStringToPtr@@QEBAPEAU__POSITION@@XZ", 0)
    ARGENTRY("mfc140u", "?GetStartPosition@CMapStringToPtr@@QBEPAU__POSITION@@XZ", 0)
    ARGENTRY("mfc140", "?GetNextAssoc@CMapStringToPtr@@QEBAXAEAPEAU__POSITION@@AEAV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@AEAPEAX@Z", 3)
    ARGENTRY("mfc140", "?GetNextAssoc@CMapStringToPtr@@QBEXAAPAU__POSITION@@AAV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@AAPAX@Z", 3)
    ARGENTRY("mfc140u", "?GetNextAssoc@CMapStringToPtr@@QEBAXAEAPEAU__POSITION@@AEAV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@AEAPEAX@Z", 3)
    ARGENTRY("mfc140u", "?GetNextAssoc@CMapStringToPtr@@QBEXAAPAU__POSITION@@AAV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@AAPAX@Z", 3)
    ARGENTRY("mfc140", "?GetHashTableSize@CMapStringToPtr@@QEBAIXZ", 0)
    ARGENTRY("mfc140", "?GetHashTableSize@CMapStringToPtr@@QBEIXZ", 0)
    ARGENTRY("mfc140u", "?GetHashTableSize@CMapStringToPtr@@QEBAIXZ", 0)
    ARGENTRY("mfc140u", "?GetHashTableSize@CMapStringToPtr@@QBEIXZ", 0)
    ARGENTRY("mfc140", "?InitHashTable@CMapStringToPtr@@QEAAXIH@Z", 2)
    ARGENTRY("mfc140", "?InitHashTable@CMapStringToPtr@@QAEXIH@Z", 2)
    ARGENTRY("mfc140u", "?InitHashTable@CMapStringToPtr@@QEAAXIH@Z", 2)
    ARGENTRY("mfc140u", "?InitHashTable@CMapStringToPtr@@QAEXIH@Z", 2)
    ARGENTRY("mfc140", "??0CMapPtrToPtr@@QEAA@_J@Z", 1)
    ARGENTRY("mfc140", "??0CMapPtrToPtr@@QAE@_J@Z", 1)
    ARGENTRY("mfc140u", "??0CMapPtrToPtr@@QEAA@_J@Z", 1)
    ARGENTRY("mfc140u", "??0CMapPtrToPtr@@QAE@_J@Z", 1)
    ARGENTRY("mfc140", "??1CMapPtrToPtr@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CMapPtrToPtr@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CMapPtrToPtr@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CMapPtrToPtr@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?GetCount@CMapPtrToPtr@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetCount@CMapPtrToPtr@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CMapPtrToPtr@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CMapPtrToPtr@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetSize@CMapPtrToPtr@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetSize@CMapPtrToPtr@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CMapPtrToPtr@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CMapPtrToPtr@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CMapPtrToPtr@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CMapPtrToPtr@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CMapPtrToPtr@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CMapPtrToPtr@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?Lookup@CMapPtrToPtr@@QEBAHPEAXAEAPEAX@Z", 2)
    ARGENTRY("mfc140", "?Lookup@CMapPtrToPtr@@QBEHPAXAAPAX@Z", 2)
    ARGENTRY("mfc140u", "?Lookup@CMapPtrToPtr@@QEBAHPEAXAEAPEAX@Z", 2)
    ARGENTRY("mfc140u", "?Lookup@CMapPtrToPtr@@QBEHPAXAAPAX@Z", 2)
    ARGENTRY("mfc140", "??ACMapPtrToPtr@@QEAAAEAPEAXPEAX@Z", 1)
    ARGENTRY("mfc140", "??ACMapPtrToPtr@@QAEAAPAXPAX@Z", 1)
    ARGENTRY("mfc140u", "??ACMapPtrToPtr@@QEAAAEAPEAXPEAX@Z", 1)
    ARGENTRY("mfc140u", "??ACMapPtrToPtr@@QAEAAPAXPAX@Z", 1)
    ARGENTRY("mfc140", "?SetAt@CMapPtrToPtr@@QEAAXPEAX0@Z", 2)
    ARGENTRY("mfc140", "?SetAt@CMapPtrToPtr@@QAEXPAX0@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CMapPtrToPtr@@QEAAXPEAX0@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CMapPtrToPtr@@QAEXPAX0@Z", 2)
    ARGENTRY("mfc140", "?RemoveKey@CMapPtrToPtr@@QEAAHPEAX@Z", 1)
    ARGENTRY("mfc140", "?RemoveKey@CMapPtrToPtr@@QAEHPAX@Z", 1)
    ARGENTRY("mfc140u", "?RemoveKey@CMapPtrToPtr@@QEAAHPEAX@Z", 1)
    ARGENTRY("mfc140u", "?RemoveKey@CMapPtrToPtr@@QAEHPAX@Z", 1)
    ARGENTRY("mfc140", "?RemoveAll@CMapPtrToPtr@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?RemoveAll@CMapPtrToPtr@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CMapPtrToPtr@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CMapPtrToPtr@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?GetStartPosition@CMapPtrToPtr@@QEBAPEAU__POSITION@@XZ", 0)
    ARGENTRY("mfc140", "?GetStartPosition@CMapPtrToPtr@@QBEPAU__POSITION@@XZ", 0)
    ARGENTRY("mfc140u", "?GetStartPosition@CMapPtrToPtr@@QEBAPEAU__POSITION@@XZ", 0)
    ARGENTRY("mfc140u", "?GetStartPosition@CMapPtrToPtr@@QBEPAU__POSITION@@XZ", 0)
    ARGENTRY("mfc140", "?GetNextAssoc@CMapPtrToPtr@@QEBAXAEAPEAU__POSITION@@AEAPEAX1@Z", 3)
    ARGENTRY("mfc140", "?GetNextAssoc@CMapPtrToPtr@@QBEXAAPAU__POSITION@@AAPAX1@Z", 3)
    ARGENTRY("mfc140u", "?GetNextAssoc@CMapPtrToPtr@@QEBAXAEAPEAU__POSITION@@AEAPEAX1@Z", 3)
    ARGENTRY("mfc140u", "?GetNextAssoc@CMapPtrToPtr@@QBEXAAPAU__POSITION@@AAPAX1@Z", 3)
    ARGENTRY("mfc140", "?GetHashTableSize@CMapPtrToPtr@@QEBAIXZ", 0)
    ARGENTRY("mfc140", "?GetHashTableSize@CMapPtrToPtr@@QBEIXZ", 0)
    ARGENTRY("mfc140u", "?GetHashTableSize@CMapPtrToPtr@@QEBAIXZ", 0)
    ARGENTRY("mfc140u", "?GetHashTableSize@CMapPtrToPtr@@QBEIXZ", 0)
    ARGENTRY("mfc140", "?InitHashTable@CMapPtrToPtr@@QEAAXIH@Z", 2)
    ARGENTRY("mfc140", "?InitHashTable@CMapPtrToPtr@@QAEXIH@Z", 2)
    ARGENTRY("mfc140u", "?InitHashTable@CMapPtrToPtr@@QEAAXIH@Z", 2)
    ARGENTRY("mfc140u", "?InitHashTable@CMapPtrToPtr@@QAEXIH@Z", 2)
    ARGENTRY("mfc140", "??0CMapWordToPtr@@QEAA@_J@Z", 1)
    ARGENTRY("mfc140", "??0CMapWordToPtr@@QAE@_J@Z", 1)
    ARGENTRY("mfc140u", "??0CMapWordToPtr@@QEAA@_J@Z", 1)
    ARGENTRY("mfc140u", "??0CMapWordToPtr@@QAE@_J@Z", 1)
    ARGENTRY("mfc140", "??1CMapWordToPtr@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CMapWordToPtr@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CMapWordToPtr@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CMapWordToPtr@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?GetCount@CMapWordToPtr@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetCount@CMapWordToPtr@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CMapWordToPtr@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CMapWordToPtr@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetSize@CMapWordToPtr@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetSize@CMapWordToPtr@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CMapWordToPtr@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CMapWordToPtr@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CMapWordToPtr@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CMapWordToPtr@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CMapWordToPtr@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CMapWordToPtr@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?Lookup@CMapWordToPtr@@QEBAHGAEAPEAX@Z", 2)
    ARGENTRY("mfc140", "?Lookup@CMapWordToPtr@@QBEHGAAPAX@Z", 2)
    ARGENTRY("mfc140u", "?Lookup@CMapWordToPtr@@QEBAHGAEAPEAX@Z", 2)
    ARGENTRY("mfc140u", "?Lookup@CMapWordToPtr@@QBEHGAAPAX@Z", 2)
    ARGENTRY("mfc140", "??ACMapWordToPtr@@QEAAAEAPEAXG@Z", 1)
    ARGENTRY("mfc140", "??ACMapWordToPtr@@QAEAAPAXG@Z", 1)
    ARGENTRY("mfc140u", "??ACMapWordToPtr@@QEAAAEAPEAXG@Z", 1)
    ARGENTRY("mfc140u", "??ACMapWordToPtr@@QAEAAPAXG@Z", 1)
    ARGENTRY("mfc140", "?SetAt@CMapWordToPtr@@QEAAXGPEAX@Z", 2)
    ARGENTRY("mfc140", "?SetAt@CMapWordToPtr@@QAEXGPAX@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CMapWordToPtr@@QEAAXGPEAX@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CMapWordToPtr@@QAEXGPAX@Z", 2)
    ARGENTRY("mfc140", "?RemoveKey@CMapWordToPtr@@QEAAHG@Z", 1)
    ARGENTRY("mfc140", "?RemoveKey@CMapWordToPtr@@QAEHG@Z", 1)
    ARGENTRY("mfc140u", "?RemoveKey@CMapWordToPtr@@QEAAHG@Z", 1)
    ARGENTRY("mfc140u", "?RemoveKey@CMapWordToPtr@@QAEHG@Z", 1)
    ARGENTRY("mfc140", "?RemoveAll@CMapWordToPtr@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?RemoveAll@CMapWordToPtr@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CMapWordToPtr@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CMapWordToPtr@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?GetStartPosition@CMapWordToPtr@@QEBAPEAU__POSITION@@XZ", 0)
    ARGENTRY("mfc140", "?GetStartPosition@CMapWordToPtr@@QBEPAU__POSITION@@XZ", 0)
    ARGENTRY("mfc140u", "?GetStartPosition@CMapWordToPtr@@QEBAPEAU__POSITION@@XZ", 0)
    ARGENTRY("mfc140u", "?GetStartPosition@CMapWordToPtr@@QBEPAU__POSITION@@XZ", 0)
    ARGENTRY("mfc140", "?GetNextAssoc@CMapWordToPtr@@QEBAXAEAPEAU__POSITION@@AEAGAEAPEAX@Z", 3)
    ARGENTRY("mfc140", "?GetNextAssoc@CMapWordToPtr@@QBEXAAPAU__POSITION@@AAGAAPAX@Z", 3)
    ARGENTRY("mfc140u", "?GetNextAssoc@CMapWordToPtr@@QEBAXAEAPEAU__POSITION@@AEAGAEAPEAX@Z", 3)
    ARGENTRY("mfc140u", "?GetNextAssoc@CMapWordToPtr@@QBEXAAPAU__POSITION@@AAGAAPAX@Z", 3)
    ARGENTRY("mfc140", "?GetHashTableSize@CMapWordToPtr@@QEBAIXZ", 0)
    ARGENTRY("mfc140", "?GetHashTableSize@CMapWordToPtr@@QBEIXZ", 0)
    ARGENTRY("mfc140u", "?GetHashTableSize@CMapWordToPtr@@QEBAIXZ", 0)
    ARGENTRY("mfc140u", "?GetHashTableSize@CMapWordToPtr@@QBEIXZ", 0)
    ARGENTRY("mfc140", "?InitHashTable@CMapWordToPtr@@QEAAXIH@Z", 2)
    ARGENTRY("mfc140", "?InitHashTable@CMapWordToPtr@@QAEXIH@Z", 2)
    ARGENTRY("mfc140u", "?InitHashTable@CMapWordToPtr@@QEAAXIH@Z", 2)
    ARGENTRY("mfc140u", "?InitHashTable@CMapWordToPtr@@QAEXIH@Z", 2)
    ARGENTRY("mfc140", "??0CMapPtrToWord@@QEAA@_J@Z", 1)
    ARGENTRY("mfc140", "??0CMapPtrToWord@@QAE@_J@Z", 1)
    ARGENTRY("mfc140u", "??0CMapPtrToWord@@QEAA@_J@Z", 1)
    ARGENTRY("mfc140u", "??0CMapPtrToWord@@QAE@_J@Z", 1)
    ARGENTRY("mfc140", "??1CMapPtrToWord@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CMapPtrToWord@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CMapPtrToWord@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CMapPtrToWord@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?GetCount@CMapPtrToWord@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetCount@CMapPtrToWord@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CMapPtrToWord@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetCount@CMapPtrToWord@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?GetSize@CMapPtrToWord@@QEBA_JXZ", 0)
    ARGENTRY("mfc140", "?GetSize@CMapPtrToWord@@QBE_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CMapPtrToWord@@QEBA_JXZ", 0)
    ARGENTRY("mfc140u", "?GetSize@CMapPtrToWord@@QBE_JXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CMapPtrToWord@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?IsEmpty@CMapPtrToWord@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CMapPtrToWord@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?IsEmpty@CMapPtrToWord@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?Lookup@CMapPtrToWord@@QEBAHPEAXAEAG@Z", 2)
    ARGENTRY("mfc140", "?Lookup@CMapPtrToWord@@QBEHPAXAAG@Z", 2)
    ARGENTRY("mfc140u", "?Lookup@CMapPtrToWord@@QEBAHPEAXAEAG@Z", 2)
    ARGENTRY("mfc140u", "?Lookup@CMapPtrToWord@@QBEHPAXAAG@Z", 2)
    ARGENTRY("mfc140", "??ACMapPtrToWord@@QEAAAEAGPEAX@Z", 1)
    ARGENTRY("mfc140", "??ACMapPtrToWord@@QAEAAGPAX@Z", 1)
    ARGENTRY("mfc140u", "??ACMapPtrToWord@@QEAAAEAGPEAX@Z", 1)
    ARGENTRY("mfc140u", "??ACMapPtrToWord@@QAEAAGPAX@Z", 1)
    ARGENTRY("mfc140", "?SetAt@CMapPtrToWord@@QEAAXPEAXG@Z", 2)
    ARGENTRY("mfc140", "?SetAt@CMapPtrToWord@@QAEXPAXG@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CMapPtrToWord@@QEAAXPEAXG@Z", 2)
    ARGENTRY("mfc140u", "?SetAt@CMapPtrToWord@@QAEXPAXG@Z", 2)
    ARGENTRY("mfc140", "?RemoveKey@CMapPtrToWord@@QEAAHPEAX@Z", 1)
    ARGENTRY("mfc140", "?RemoveKey@CMapPtrToWord@@QAEHPAX@Z", 1)
    ARGENTRY("mfc140u", "?RemoveKey@CMapPtrToWord@@QEAAHPEAX@Z", 1)
    ARGENTRY("mfc140u", "?RemoveKey@CMapPtrToWord@@QAEHPAX@Z", 1)
    ARGENTRY("mfc140", "?RemoveAll@CMapPtrToWord@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?RemoveAll@CMapPtrToWord@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CMapPtrToWord@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?RemoveAll@CMapPtrToWord@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?GetStartPosition@CMapPtrToWord@@QEBAPEAU__POSITION@@XZ", 0)
    ARGENTRY("mfc140", "?GetStartPosition@CMapPtrToWord@@QBEPAU__POSITION@@XZ", 0)
    ARGENTRY("mfc140u", "?GetStartPosition@CMapPtrToWord@@QEBAPEAU__POSITION@@XZ", 0)
    ARGENTRY("mfc140u", "?GetStartPosition@CMapPtrToWord@@QBEPAU__POSITION@@XZ", 0)
    ARGENTRY("mfc140", "?GetNextAssoc@CMapPtrToWord@@QEBAXAEAPEAU__POSITION@@AEAPEAXAEAG@Z", 3)
    ARGENTRY("mfc140", "?GetNextAssoc@CMapPtrToWord@@QBEXAAPAU__POSITION@@AAPAXAAG@Z", 3)
    ARGENTRY("mfc140u", "?GetNextAssoc@CMapPtrToWord@@QEBAXAEAPEAU__POSITION@@AEAPEAXAEAG@Z", 3)
    ARGENTRY("mfc140u", "?GetNextAssoc@CMapPtrToWord@@QBEXAAPAU__POSITION@@AAPAXAAG@Z", 3)
    ARGENTRY("mfc140", "?GetHashTableSize@CMapPtrToWord@@QEBAIXZ", 0)
    ARGENTRY("mfc140", "?GetHashTableSize@CMapPtrToWord@@QBEIXZ", 0)
    ARGENTRY("mfc140u", "?GetHashTableSize@CMapPtrToWord@@QEBAIXZ", 0)
    ARGENTRY("mfc140u", "?GetHashTableSize@CMapPtrToWord@@QBEIXZ", 0)
    ARGENTRY("mfc140", "?InitHashTable@CMapPtrToWord@@QEAAXIH@Z", 2)
    ARGENTRY("mfc140", "?InitHashTable@CMapPtrToWord@@QAEXIH@Z", 2)
    ARGENTRY("mfc140u", "?InitHashTable@CMapPtrToWord@@QEAAXIH@Z", 2)
    ARGENTRY("mfc140u", "?InitHashTable@CMapPtrToWord@@QAEXIH@Z", 2)
    ARGENTRY("mfc140", "??0CException@@QEAA@H@Z", 1)
    ARGENTRY("mfc140", "??0CException@@QAE@H@Z", 1)
    ARGENTRY("mfc140u", "??0CException@@QEAA@H@Z", 1)
    ARGENTRY("mfc140u", "??0CException@@QAE@H@Z", 1)
    ARGENTRY("mfc140", "??1CException@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CException@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CException@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CException@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?GetErrorMessage@CException@@UEAAHPEADIPEAI@Z", 3)
    ARGENTRY("mfc140", "?GetErrorMessage@CException@@UAEHPADIPAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CException@@UEAAHPEADIPEAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CException@@UAEHPADIPAI@Z", 3)
    ARGENTRY("mfc140", "?GetErrorMessage@CException@@UEAAHPEA_WIPEAI@Z", 3)
    ARGENTRY("mfc140", "?GetErrorMessage@CException@@UAEHPA_WIPAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CException@@UEAAHPEA_WIPEAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CException@@UAEHPA_WIPAI@Z", 3)
    ARGENTRY("mfc140", "?ReportError@CException@@UEAAHII@Z", 2)
    ARGENTRY("mfc140", "?ReportError@CException@@UAEHII@Z", 2)
    ARGENTRY("mfc140u", "?ReportError@CException@@UEAAHII@Z", 2)
    ARGENTRY("mfc140u", "?ReportError@CException@@UAEHII@Z", 2)
    ARGENTRY("mfc140", "?Delete@CException@@UEAAXXZ", 0)
    ARGENTRY("mfc140", "?Delete@CException@@UAEXXZ", 0)
    ARGENTRY("mfc140u", "?Delete@CException@@UEAAXXZ", 0)
    ARGENTRY("mfc140u", "?Delete@CException@@UAEXXZ", 0)
    ARGENTRY("mfc140", "??0CMemoryException@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??0CMemoryException@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??0CMemoryException@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??0CMemoryException@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??1CMemoryException@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CMemoryException@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CMemoryException@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CMemoryException@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?GetErrorMessage@CMemoryException@@UEAAHPEADIPEAI@Z", 3)
    ARGENTRY("mfc140", "?GetErrorMessage@CMemoryException@@UAEHPADIPAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CMemoryException@@UEAAHPEADIPEAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CMemoryException@@UAEHPADIPAI@Z", 3)
    ARGENTRY("mfc140", "?GetErrorMessage@CMemoryException@@UEAAHPEA_WIPEAI@Z", 3)
    ARGENTRY("mfc140", "?GetErrorMessage@CMemoryException@@UAEHPA_WIPAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CMemoryException@@UEAAHPEA_WIPEAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CMemoryException@@UAEHPA_WIPAI@Z", 3)
    ARGENTRY("mfc140", "??0CNotSupportedException@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??0CNotSupportedException@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??0CNotSupportedException@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??0CNotSupportedException@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??1CNotSupportedException@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CNotSupportedException@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CNotSupportedException@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CNotSupportedException@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?GetErrorMessage@CNotSupportedException@@UEAAHPEADIPEAI@Z", 3)
    ARGENTRY("mfc140", "?GetErrorMessage@CNotSupportedException@@UAEHPADIPAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CNotSupportedException@@UEAAHPEADIPEAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CNotSupportedException@@UAEHPADIPAI@Z", 3)
    ARGENTRY("mfc140", "?GetErrorMessage@CNotSupportedException@@UEAAHPEA_WIPEAI@Z", 3)
    ARGENTRY("mfc140", "?GetErrorMessage@CNotSupportedException@@UAEHPA_WIPAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CNotSupportedException@@UEAAHPEA_WIPEAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CNotSupportedException@@UAEHPA_WIPAI@Z", 3)
    ARGENTRY("mfc140", "??0CResourceException@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??0CResourceException@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??0CResourceException@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??0CResourceException@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??1CResourceException@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CResourceException@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CResourceException@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CResourceException@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?GetErrorMessage@CResourceException@@UEAAHPEADIPEAI@Z", 3)
    ARGENTRY("mfc140", "?GetErrorMessage@CResourceException@@UAEHPADIPAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CResourceException@@UEAAHPEADIPEAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CResourceException@@UAEHPADIPAI@Z", 3)
    ARGENTRY("mfc140", "?GetErrorMessage@CResourceException@@UEAAHPEA_WIPEAI@Z", 3)
    ARGENTRY("mfc140", "?GetErrorMessage@CResourceException@@UAEHPA_WIPAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CResourceException@@UEAAHPEA_WIPEAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CResourceException@@UAEHPA_WIPAI@Z", 3)
    ARGENTRY("mfc140", "??0CUserException@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??0CUserException@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??0CUserException@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??0CUserException@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??1CUserException@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CUserException@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CUserException@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CUserException@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?GetErrorMessage@CUserException@@UEAAHPEADIPEAI@Z", 3)
    ARGENTRY("mfc140", "?GetErrorMessage@CUserException@@UAEHPADIPAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CUserException@@UEAAHPEADIPEAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CUserException@@UAEHPADIPAI@Z", 3)
    ARGENTRY("mfc140", "?GetErrorMessage@CUserException@@UEAAHPEA_WIPEAI@Z", 3)
    ARGENTRY("mfc140", "?GetErrorMessage@CUserException@@UAEHPA_WIPAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CUserException@@UEAAHPEA_WIPEAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CUserException@@UAEHPA_WIPAI@Z", 3)
    ARGENTRY("mfc140", "??0CFileException@@QEAA@HJPEBD@Z", 3)
    ARGENTRY("mfc140", "??0CFileException@@QAE@HJPBD@Z", 3)
    ARGENTRY("mfc140u", "??0CFileException@@QEAA@HJPEB_W@Z", 3)
    ARGENTRY("mfc140u", "??0CFileException@@QAE@HJPB_W@Z", 3)
    ARGENTRY("mfc140", "??1CFileException@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CFileException@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CFileException@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CFileException@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?GetErrorMessage@CFileException@@UEAAHPEADIPEAI@Z", 3)
    ARGENTRY("mfc140", "?GetErrorMessage@CFileException@@UAEHPADIPAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CFileException@@UEAAHPEADIPEAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CFileException@@UAEHPADIPAI@Z", 3)
    ARGENTRY("mfc140", "?GetErrorMessage@CFileException@@UEAAHPEA_WIPEAI@Z", 3)
    ARGENTRY("mfc140", "?GetErrorMessage@CFileException@@UAEHPA_WIPAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CFileException@@UEAAHPEA_WIPEAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CFileException@@UAEHPA_WIPAI@Z", 3)
    ARGENTRY("mfc140", "?OsErrorToException@CFileException@@SAHJ@Z", 1)
    ARGENTRY("mfc140u", "?OsErrorToException@CFileException@@SAHJ@Z", 1)
    ARGENTRY("mfc140", "?ThrowOsError@CFileException@@SAXJPEBD@Z", 2)
    ARGENTRY("mfc140", "?ThrowOsError@CFileException@@SAXJPBD@Z", 2)
    ARGENTRY("mfc140u", "?ThrowOsError@CFileException@@SAXJPEB_W@Z", 2)
    ARGENTRY("mfc140u", "?ThrowOsError@CFileException@@SAXJPB_W@Z", 2)
    ARGENTRY("mfc140", "?ThrowErrno@CFileException@@SAXHPEBD@Z", 2)
    ARGENTRY("mfc140", "?ThrowErrno@CFileException@@SAXHPBD@Z", 2)
    ARGENTRY("mfc140u", "?ThrowErrno@CFileException@@SAXHPEB_W@Z", 2)
    ARGENTRY("mfc140u", "?ThrowErrno@CFileException@@SAXHPB_W@Z", 2)
    ARGENTRY("mfc140", "??0CArchiveException@@QEAA@HPEBD@Z", 2)
    ARGENTRY("mfc140", "??0CArchiveException@@QAE@HPBD@Z", 2)
    ARGENTRY("mfc140u", "??0CArchiveException@@QEAA@HPEB_W@Z", 2)
    ARGENTRY("mfc140u", "??0CArchiveException@@QAE@HPB_W@Z", 2)
    ARGENTRY("mfc140", "??1CArchiveException@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CArchiveException@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CArchiveException@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CArchiveException@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?GetErrorMessage@CArchiveException@@UEAAHPEADIPEAI@Z", 3)
    ARGENTRY("mfc140", "?GetErrorMessage@CArchiveException@@UAEHPADIPAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CArchiveException@@UEAAHPEADIPEAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CArchiveException@@UAEHPADIPAI@Z", 3)
    ARGENTRY("mfc140", "?GetErrorMessage@CArchiveException@@UEAAHPEA_WIPEAI@Z", 3)
    ARGENTRY("mfc140", "?GetErrorMessage@CArchiveException@@UAEHPA_WIPAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CArchiveException@@UEAAHPEA_WIPEAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CArchiveException@@UAEHPA_WIPAI@Z", 3)
    ARGENTRY("mfc140", "??0CInvalidArgException@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??0CInvalidArgException@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??0CInvalidArgException@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??0CInvalidArgException@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??1CInvalidArgException@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CInvalidArgException@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CInvalidArgException@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CInvalidArgException@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?GetErrorMessage@CInvalidArgException@@UEAAHPEADIPEAI@Z", 3)
    ARGENTRY("mfc140", "?GetErrorMessage@CInvalidArgException@@UAEHPADIPAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CInvalidArgException@@UEAAHPEADIPEAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CInvalidArgException@@UAEHPADIPAI@Z", 3)
    ARGENTRY("mfc140", "?GetErrorMessage@CInvalidArgException@@UEAAHPEA_WIPEAI@Z", 3)
    ARGENTRY("mfc140", "?GetErrorMessage@CInvalidArgException@@UAEHPA_WIPAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CInvalidArgException@@UEAAHPEA_WIPEAI@Z", 3)
    ARGENTRY("mfc140u", "?GetErrorMessage@CInvalidArgException@@UAEHPA_WIPAI@Z", 3)
    ARGENTRY("mfc140", "??0CFile@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??0CFile@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??0CFile@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??0CFile@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??0CFile@@QEAA@PEAX@Z", 1)
    ARGENTRY("mfc140", "??0CFile@@QAE@PAX@Z", 1)
    ARGENTRY("mfc140u", "??0CFile@@QEAA@PEAX@Z", 1)
    ARGENTRY("mfc140u", "??0CFile@@QAE@PAX@Z", 1)
    ARGENTRY("mfc140", "??0CFile@@QEAA@PEBDI@Z", 2)
    ARGENTRY("mfc140", "??0CFile@@QAE@PBDI@Z", 2)
    ARGENTRY("mfc140u", "??0CFile@@QEAA@PEB_WI@Z", 2)
    ARGENTRY("mfc140u", "??0CFile@@QAE@PB_WI@Z", 2)
    ARGENTRY("mfc140", "??1CFile@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CFile@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CFile@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CFile@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?Open@CFile@@UEAAHPEBDIPEAVCFileException@@@Z", 3)
    ARGENTRY("mfc140", "?Open@CFile@@UAEHPBDIPAVCFileException@@@Z", 3)
    ARGENTRY("mfc140u", "?Open@CFile@@UEAAHPEB_WIPEAVCFileException@@@Z", 3)
    ARGENTRY("mfc140u", "?Open@CFile@@UAEHPB_WIPAVCFileException@@@Z", 3)
    ARGENTRY("mfc140", "?Close@CFile@@UEAAXXZ", 0)
    ARGENTRY("mfc140", "?Close@CFile@@UAEXXZ", 0)
    ARGENTRY("mfc140u", "?Close@CFile@@UEAAXXZ", 0)
    ARGENTRY("mfc140u", "?Close@CFile@@UAEXXZ", 0)
    ARGENTRY("mfc140", "?Abort@CFile@@UEAAXXZ", 0)
    ARGENTRY("mfc140", "?Abort@CFile@@UAEXXZ", 0)
    ARGENTRY("mfc140u", "?Abort@CFile@@UEAAXXZ", 0)
    ARGENTRY("mfc140u", "?Abort@CFile@@UAEXXZ", 0)
    ARGENTRY("mfc140", "?Read@CFile@@UEAAIPEAXI@Z", 2)
    ARGENTRY("mfc140", "?Read@CFile@@UAEIPAXI@Z", 2)
    ARGENTRY("mfc140u", "?Read@CFile@@UEAAIPEAXI@Z", 2)
    ARGENTRY("mfc140u", "?Read@CFile@@UAEIPAXI@Z", 2)
    ARGENTRY("mfc140", "?Write@CFile@@UEAAXPEBXI@Z", 2)
    ARGENTRY("mfc140", "?Write@CFile@@UAEXPBXI@Z", 2)
    ARGENTRY("mfc140u", "?Write@CFile@@UEAAXPEBXI@Z", 2)
    ARGENTRY("mfc140u", "?Write@CFile@@UAEXPBXI@Z", 2)
    ARGENTRY("mfc140", "?Seek@CFile@@UEAA_K_JI@Z", 2)
    ARGENTRY("mfc140", "?Seek@CFile@@UAE_K_JI@Z", 2)
    ARGENTRY("mfc140u", "?Seek@CFile@@UEAA_K_JI@Z", 2)
    ARGENTRY("mfc140u", "?Seek@CFile@@UAE_K_JI@Z", 2)
    ARGENTRY("mfc140", "?GetPosition@CFile@@UEBA_KXZ", 0)
    ARGENTRY("mfc140", "?GetPosition@CFile@@UBE_KXZ", 0)
    ARGENTRY("mfc140u", "?GetPosition@CFile@@UEBA_KXZ", 0)
    ARGENTRY("mfc140u", "?GetPosition@CFile@@UBE_KXZ", 0)
    ARGENTRY("mfc140", "?GetLength@CFile@@UEBA_KXZ", 0)
    ARGENTRY("mfc140", "?GetLength@CFile@@UBE_KXZ", 0)
    ARGENTRY("mfc140u", "?GetLength@CFile@@UEBA_KXZ", 0)
    ARGENTRY("mfc140u", "?GetLength@CFile@@UBE_KXZ", 0)
    ARGENTRY("mfc140", "?SetLength@CFile@@UEAAX_K@Z", 1)
    ARGENTRY("mfc140", "?SetLength@CFile@@UAEX_K@Z", 1)
    ARGENTRY("mfc140u", "?SetLength@CFile@@UEAAX_K@Z", 1)
    ARGENTRY("mfc140u", "?SetLength@CFile@@UAEX_K@Z", 1)
    ARGENTRY("mfc140", "?Flush@CFile@@UEAAXXZ", 0)
    ARGENTRY("mfc140", "?Flush@CFile@@UAEXXZ", 0)
    ARGENTRY("mfc140u", "?Flush@CFile@@UEAAXXZ", 0)
    ARGENTRY("mfc140u", "?Flush@CFile@@UAEXXZ", 0)
    ARGENTRY("mfc140", "?LockRange@CFile@@UEAAX_K0@Z", 2)
    ARGENTRY("mfc140", "?LockRange@CFile@@UAEX_K0@Z", 2)
    ARGENTRY("mfc140u", "?LockRange@CFile@@UEAAX_K0@Z", 2)
    ARGENTRY("mfc140u", "?LockRange@CFile@@UAEX_K0@Z", 2)
    ARGENTRY("mfc140", "?UnlockRange@CFile@@UEAAX_K0@Z", 2)
    ARGENTRY("mfc140", "?UnlockRange@CFile@@UAEX_K0@Z", 2)
    ARGENTRY("mfc140u", "?UnlockRange@CFile@@UEAAX_K0@Z", 2)
    ARGENTRY("mfc140u", "?UnlockRange@CFile@@UAEX_K0@Z", 2)
    ARGENTRY("mfc140", "?Duplicate@CFile@@UEBAPEAV1@XZ", 0)
    ARGENTRY("mfc140", "?Duplicate@CFile@@UBEPAV1@XZ", 0)
    ARGENTRY("mfc140u", "?Duplicate@CFile@@UEBAPEAV1@XZ", 0)
    ARGENTRY("mfc140u", "?Duplicate@CFile@@UBEPAV1@XZ", 0)
    ARGENTRY("mfc140", "?GetFileName@CFile@@UEBA?AV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140", "?GetFileName@CFile@@UBE?AV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140u", "?GetFileName@CFile@@UEBA?AV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140u", "?GetFileName@CFile@@UBE?AV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140", "?GetFilePath@CFile@@UEBA?AV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140", "?GetFilePath@CFile@@UBE?AV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140u", "?GetFilePath@CFile@@UEBA?AV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140u", "?GetFilePath@CFile@@UBE?AV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140", "?GetFileTitle@CFile@@UEBA?AV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140", "?GetFileTitle@CFile@@UBE?AV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140u", "?GetFileTitle@CFile@@UEBA?AV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140u", "?GetFileTitle@CFile@@UBE?AV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@XZ", 0)
    ARGENTRY("mfc140", "?SeekToBegin@CFile@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?SeekToBegin@CFile@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?SeekToBegin@CFile@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?SeekToBegin@CFile@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?SeekToEnd@CFile@@QEAA_KXZ", 0)
    ARGENTRY("mfc140", "?SeekToEnd@CFile@@QAE_KXZ", 0)
    ARGENTRY("mfc140u", "?SeekToEnd@CFile@@QEAA_KXZ", 0)
    ARGENTRY("mfc140u", "?SeekToEnd@CFile@@QAE_KXZ", 0)
    ARGENTRY("mfc140", "?Rename@CFile@@SAXPEBD0@Z", 2)
    ARGENTRY("mfc140", "?Rename@CFile@@SAXPBD0@Z", 2)
    ARGENTRY("mfc140u", "?Rename@CFile@@SAXPEB_W0@Z", 2)
    ARGENTRY("mfc140u", "?Rename@CFile@@SAXPB_W0@Z", 2)
    ARGENTRY("mfc140", "?Remove@CFile@@SAXPEBD@Z", 1)
    ARGENTRY("mfc140", "?Remove@CFile@@SAXPBD@Z", 1)
    ARGENTRY("mfc140u", "?Remove@CFile@@SAXPEB_W@Z", 1)
    ARGENTRY("mfc140u", "?Remove@CFile@@SAXPB_W@Z", 1)
    ARGENTRY("mfc140", "?GetStatus@CFile@@SAHPEBDAEAUCFileStatus@@@Z", 2)
    ARGENTRY("mfc140", "?GetStatus@CFile@@SAHPBDAAUCFileStatus@@@Z", 2)
    ARGENTRY("mfc140u", "?GetStatus@CFile@@SAHPEB_WAEAUCFileStatus@@@Z", 2)
    ARGENTRY("mfc140u", "?GetStatus@CFile@@SAHPB_WAAUCFileStatus@@@Z", 2)
    ARGENTRY("mfc140", "?SetStatus@CFile@@SAXPEBDAEBUCFileStatus@@@Z", 2)
    ARGENTRY("mfc140", "?SetStatus@CFile@@SAXPBDABUCFileStatus@@@Z", 2)
    ARGENTRY("mfc140u", "?SetStatus@CFile@@SAXPEB_WAEBUCFileStatus@@@Z", 2)
    ARGENTRY("mfc140u", "?SetStatus@CFile@@SAXPB_WABUCFileStatus@@@Z", 2)
    ARGENTRY("mfc140", "??0CStdioFile@@QEAA@XZ", 0)
    ARGENTRY("mfc140", "??0CStdioFile@@QAE@XZ", 0)
    ARGENTRY("mfc140u", "??0CStdioFile@@QEAA@XZ", 0)
    ARGENTRY("mfc140u", "??0CStdioFile@@QAE@XZ", 0)
    ARGENTRY("mfc140", "??0CStdioFile@@QEAA@PEAU_iobuf@@@Z", 1)
    ARGENTRY("mfc140", "??0CStdioFile@@QAE@PAU_iobuf@@@Z", 1)
    ARGENTRY("mfc140u", "??0CStdioFile@@QEAA@PEAU_iobuf@@@Z", 1)
    ARGENTRY("mfc140u", "??0CStdioFile@@QAE@PAU_iobuf@@@Z", 1)
    ARGENTRY("mfc140", "??0CStdioFile@@QEAA@PEBDI@Z", 2)
    ARGENTRY("mfc140", "??0CStdioFile@@QAE@PBDI@Z", 2)
    ARGENTRY("mfc140u", "??0CStdioFile@@QEAA@PEB_WI@Z", 2)
    ARGENTRY("mfc140u", "??0CStdioFile@@QAE@PB_WI@Z", 2)
    ARGENTRY("mfc140", "??1CStdioFile@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CStdioFile@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CStdioFile@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CStdioFile@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?Open@CStdioFile@@UEAAHPEBDIPEAVCFileException@@@Z", 3)
    ARGENTRY("mfc140", "?Open@CStdioFile@@UAEHPBDIPAVCFileException@@@Z", 3)
    ARGENTRY("mfc140u", "?Open@CStdioFile@@UEAAHPEB_WIPEAVCFileException@@@Z", 3)
    ARGENTRY("mfc140u", "?Open@CStdioFile@@UAEHPB_WIPAVCFileException@@@Z", 3)
    ARGENTRY("mfc140", "?ReadString@CStdioFile@@UEAAPEADPEADI@Z", 2)
    ARGENTRY("mfc140", "?ReadString@CStdioFile@@UAEPADPADI@Z", 2)
    ARGENTRY("mfc140u", "?ReadString@CStdioFile@@UEAAPEA_WPEA_WI@Z", 2)
    ARGENTRY("mfc140u", "?ReadString@CStdioFile@@UAEPA_WPA_WI@Z", 2)
    ARGENTRY("mfc140", "?ReadString@CStdioFile@@UEAAHAEAV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140", "?ReadString@CStdioFile@@UAEHAAV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140u", "?ReadString@CStdioFile@@UEAAHAEAV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140u", "?ReadString@CStdioFile@@UAEHAAV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140", "?WriteString@CStdioFile@@UEAAXPEBD@Z", 1)
    ARGENTRY("mfc140", "?WriteString@CStdioFile@@UAEXPBD@Z", 1)
    ARGENTRY("mfc140u", "?WriteString@CStdioFile@@UEAAXPEB_W@Z", 1)
    ARGENTRY("mfc140u", "?WriteString@CStdioFile@@UAEXPB_W@Z", 1)
    ARGENTRY("mfc140", "??0CArchive@@QEAA@PEAVCFile@@IIPEAX@Z", 4)
    ARGENTRY("mfc140", "??0CArchive@@QAE@PAVCFile@@IIPAX@Z", 4)
    ARGENTRY("mfc140u", "??0CArchive@@QEAA@PEAVCFile@@IIPEAX@Z", 4)
    ARGENTRY("mfc140u", "??0CArchive@@QAE@PAVCFile@@IIPAX@Z", 4)
    ARGENTRY("mfc140", "??1CArchive@@UEAA@XZ", 0)
    ARGENTRY("mfc140", "??1CArchive@@UAE@XZ", 0)
    ARGENTRY("mfc140u", "??1CArchive@@UEAA@XZ", 0)
    ARGENTRY("mfc140u", "??1CArchive@@UAE@XZ", 0)
    ARGENTRY("mfc140", "?IsStoring@CArchive@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?IsStoring@CArchive@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?IsStoring@CArchive@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?IsStoring@CArchive@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?IsLoading@CArchive@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?IsLoading@CArchive@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?IsLoading@CArchive@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?IsLoading@CArchive@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?IsBufferEmpty@CArchive@@QEBAHXZ", 0)
    ARGENTRY("mfc140", "?IsBufferEmpty@CArchive@@QBEHXZ", 0)
    ARGENTRY("mfc140u", "?IsBufferEmpty@CArchive@@QEBAHXZ", 0)
    ARGENTRY("mfc140u", "?IsBufferEmpty@CArchive@@QBEHXZ", 0)
    ARGENTRY("mfc140", "?GetFile@CArchive@@QEBAPEAVCFile@@XZ", 0)
    ARGENTRY("mfc140", "?GetFile@CArchive@@QBEPAVCFile@@XZ", 0)
    ARGENTRY("mfc140u", "?GetFile@CArchive@@QEBAPEAVCFile@@XZ", 0)
    ARGENTRY("mfc140u", "?GetFile@CArchive@@QBEPAVCFile@@XZ", 0)
    ARGENTRY("mfc140", "?Flush@CArchive@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?Flush@CArchive@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?Flush@CArchive@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?Flush@CArchive@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?Close@CArchive@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?Close@CArchive@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?Close@CArchive@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?Close@CArchive@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?Abort@CArchive@@QEAAXXZ", 0)
    ARGENTRY("mfc140", "?Abort@CArchive@@QAEXXZ", 0)
    ARGENTRY("mfc140u", "?Abort@CArchive@@QEAAXXZ", 0)
    ARGENTRY("mfc140u", "?Abort@CArchive@@QAEXXZ", 0)
    ARGENTRY("mfc140", "?Write@CArchive@@QEAAXPEBXI@Z", 2)
    ARGENTRY("mfc140", "?Write@CArchive@@QAEXPBXI@Z", 2)
    ARGENTRY("mfc140u", "?Write@CArchive@@QEAAXPEBXI@Z", 2)
    ARGENTRY("mfc140u", "?Write@CArchive@@QAEXPBXI@Z", 2)
    ARGENTRY("mfc140", "?Read@CArchive@@QEAAIPEAXI@Z", 2)
    ARGENTRY("mfc140", "?Read@CArchive@@QAEIPAXI@Z", 2)
    ARGENTRY("mfc140u", "?Read@CArchive@@QEAAIPEAXI@Z", 2)
    ARGENTRY("mfc140u", "?Read@CArchive@@QAEIPAXI@Z", 2)
    ARGENTRY("mfc140", "?WriteString@CArchive@@QEAAXPEBD@Z", 1)
    ARGENTRY("mfc140", "?WriteString@CArchive@@QAEXPBD@Z", 1)
    ARGENTRY("mfc140u", "?WriteString@CArchive@@QEAAXPEB_W@Z", 1)
    ARGENTRY("mfc140u", "?WriteString@CArchive@@QAEXPB_W@Z", 1)
    ARGENTRY("mfc140", "?ReadString@CArchive@@QEAAHAEAV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140", "?ReadString@CArchive@@QAEHAAV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140u", "?ReadString@CArchive@@QEAAHAEAV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140u", "?ReadString@CArchive@@QAEHAAV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140", "?ReadString@CArchive@@QEAAPEADPEADI@Z", 2)
    ARGENTRY("mfc140", "?ReadString@CArchive@@QAEPADPADI@Z", 2)
    ARGENTRY("mfc140u", "?ReadString@CArchive@@QEAAPEA_WPEA_WI@Z", 2)
    ARGENTRY("mfc140u", "?ReadString@CArchive@@QAEPA_WPA_WI@Z", 2)
    ARGENTRY("mfc140", "??6CArchive@@QEAAAEAV0@E@Z", 1)
    ARGENTRY("mfc140", "??6CArchive@@QAEAAV0@E@Z", 1)
    ARGENTRY("mfc140u", "??6CArchive@@QEAAAEAV0@E@Z", 1)
    ARGENTRY("mfc140u", "??6CArchive@@QAEAAV0@E@Z", 1)
    ARGENTRY("mfc140", "??6CArchive@@QEAAAEAV0@G@Z", 1)
    ARGENTRY("mfc140", "??6CArchive@@QAEAAV0@G@Z", 1)
    ARGENTRY("mfc140u", "??6CArchive@@QEAAAEAV0@G@Z", 1)
    ARGENTRY("mfc140u", "??6CArchive@@QAEAAV0@G@Z", 1)
    ARGENTRY("mfc140", "??6CArchive@@QEAAAEAV0@K@Z", 1)
    ARGENTRY("mfc140", "??6CArchive@@QAEAAV0@K@Z", 1)
    ARGENTRY("mfc140u", "??6CArchive@@QEAAAEAV0@K@Z", 1)
    ARGENTRY("mfc140u", "??6CArchive@@QAEAAV0@K@Z", 1)
    ARGENTRY("mfc140", "??6CArchive@@QEAAAEAV0@J@Z", 1)
    ARGENTRY("mfc140", "??6CArchive@@QAEAAV0@J@Z", 1)
    ARGENTRY("mfc140u", "??6CArchive@@QEAAAEAV0@J@Z", 1)
    ARGENTRY("mfc140u", "??6CArchive@@QAEAAV0@J@Z", 1)
    ARGENTRY("mfc140", "??6CArchive@@QEAAAEAV0@H@Z", 1)
    ARGENTRY("mfc140", "??6CArchive@@QAEAAV0@H@Z", 1)
    ARGENTRY("mfc140u", "??6CArchive@@QEAAAEAV0@H@Z", 1)
    ARGENTRY("mfc140u", "??6CArchive@@QAEAAV0@H@Z", 1)
    ARGENTRY("mfc140", "??6CArchive@@QEAAAEAV0@I@Z", 1)
    ARGENTRY("mfc140", "??6CArchive@@QAEAAV0@I@Z", 1)
    ARGENTRY("mfc140u", "??6CArchive@@QEAAAEAV0@I@Z", 1)
    ARGENTRY("mfc140u", "??6CArchive@@QAEAAV0@I@Z", 1)
    ARGENTRY("mfc140", "??6CArchive@@QEAAAEAV0@M@Z", 1)
    ARGENTRY("mfc140", "??6CArchive@@QAEAAV0@M@Z", 1)
    ARGENTRY("mfc140u", "??6CArchive@@QEAAAEAV0@M@Z", 1)
    ARGENTRY("mfc140u", "??6CArchive@@QAEAAV0@M@Z", 1)
    ARGENTRY("mfc140", "??6CArchive@@QEAAAEAV0@N@Z", 1)
    ARGENTRY("mfc140", "??6CArchive@@QAEAAV0@N@Z", 1)
    ARGENTRY("mfc140u", "??6CArchive@@QEAAAEAV0@N@Z", 1)
    ARGENTRY("mfc140u", "??6CArchive@@QAEAAV0@N@Z", 1)
    ARGENTRY("mfc140", "??6CArchive@@QEAAAEAV0@_J@Z", 1)
    ARGENTRY("mfc140", "??6CArchive@@QAEAAV0@_J@Z", 1)
    ARGENTRY("mfc140u", "??6CArchive@@QEAAAEAV0@_J@Z", 1)
    ARGENTRY("mfc140u", "??6CArchive@@QAEAAV0@_J@Z", 1)
    ARGENTRY("mfc140", "??6CArchive@@QEAAAEAV0@_K@Z", 1)
    ARGENTRY("mfc140", "??6CArchive@@QAEAAV0@_K@Z", 1)
    ARGENTRY("mfc140u", "??6CArchive@@QEAAAEAV0@_K@Z", 1)
    ARGENTRY("mfc140u", "??6CArchive@@QAEAAV0@_K@Z", 1)
    ARGENTRY("mfc140", "??6CArchive@@QEAAAEAV0@AEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140", "??6CArchive@@QAEAAV0@ABV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140u", "??6CArchive@@QEAAAEAV0@AEBV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140u", "??6CArchive@@QAEAAV0@ABV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140", "??6CArchive@@QEAAAEAV0@AEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140", "??6CArchive@@QAEAAV0@ABV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140u", "??6CArchive@@QEAAAEAV0@AEBV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140u", "??6CArchive@@QAEAAV0@ABV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140", "??5CArchive@@QEAAAEAV0@AEAE@Z", 1)
    ARGENTRY("mfc140", "??5CArchive@@QAEAAV0@AAE@Z", 1)
    ARGENTRY("mfc140u", "??5CArchive@@QEAAAEAV0@AEAE@Z", 1)
    ARGENTRY("mfc140u", "??5CArchive@@QAEAAV0@AAE@Z", 1)
    ARGENTRY("mfc140", "??5CArchive@@QEAAAEAV0@AEAG@Z", 1)
    ARGENTRY("mfc140", "??5CArchive@@QAEAAV0@AAG@Z", 1)
    ARGENTRY("mfc140u", "??5CArchive@@QEAAAEAV0@AEAG@Z", 1)
    ARGENTRY("mfc140u", "??5CArchive@@QAEAAV0@AAG@Z", 1)
    ARGENTRY("mfc140", "??5CArchive@@QEAAAEAV0@AEAK@Z", 1)
    ARGENTRY("mfc140", "??5CArchive@@QAEAAV0@AAK@Z", 1)
    ARGENTRY("mfc140u", "??5CArchive@@QEAAAEAV0@AEAK@Z", 1)
    ARGENTRY("mfc140u", "??5CArchive@@QAEAAV0@AAK@Z", 1)
    ARGENTRY("mfc140", "??5CArchive@@QEAAAEAV0@AEAJ@Z", 1)
    ARGENTRY("mfc140", "??5CArchive@@QAEAAV0@AAJ@Z", 1)
    ARGENTRY("mfc140u", "??5CArchive@@QEAAAEAV0@AEAJ@Z", 1)
    ARGENTRY("mfc140u", "??5CArchive@@QAEAAV0@AAJ@Z", 1)
    ARGENTRY("mfc140", "??5CArchive@@QEAAAEAV0@AEAH@Z", 1)
    ARGENTRY("mfc140", "??5CArchive@@QAEAAV0@AAH@Z", 1)
    ARGENTRY("mfc140u", "??5CArchive@@QEAAAEAV0@AEAH@Z", 1)
    ARGENTRY("mfc140u", "??5CArchive@@QAEAAV0@AAH@Z", 1)
    ARGENTRY("mfc140", "??5CArchive@@QEAAAEAV0@AEAI@Z", 1)
    ARGENTRY("mfc140", "??5CArchive@@QAEAAV0@AAI@Z", 1)
    ARGENTRY("mfc140u", "??5CArchive@@QEAAAEAV0@AEAI@Z", 1)
    ARGENTRY("mfc140u", "??5CArchive@@QAEAAV0@AAI@Z", 1)
    ARGENTRY("mfc140", "??5CArchive@@QEAAAEAV0@AEAM@Z", 1)
    ARGENTRY("mfc140", "??5CArchive@@QAEAAV0@AAM@Z", 1)
    ARGENTRY("mfc140u", "??5CArchive@@QEAAAEAV0@AEAM@Z", 1)
    ARGENTRY("mfc140u", "??5CArchive@@QAEAAV0@AAM@Z", 1)
    ARGENTRY("mfc140", "??5CArchive@@QEAAAEAV0@AEAN@Z", 1)
    ARGENTRY("mfc140", "??5CArchive@@QAEAAV0@AAN@Z", 1)
    ARGENTRY("mfc140u", "??5CArchive@@QEAAAEAV0@AEAN@Z", 1)
    ARGENTRY("mfc140u", "??5CArchive@@QAEAAV0@AAN@Z", 1)
    ARGENTRY("mfc140", "??5CArchive@@QEAAAEAV0@AEA_J@Z", 1)
    ARGENTRY("mfc140", "??5CArchive@@QAEAAV0@AA_J@Z", 1)
    ARGENTRY("mfc140u", "??5CArchive@@QEAAAEAV0@AEA_J@Z", 1)
    ARGENTRY("mfc140u", "??5CArchive@@QAEAAV0@AA_J@Z", 1)
    ARGENTRY("mfc140", "??5CArchive@@QEAAAEAV0@AEA_K@Z", 1)
    ARGENTRY("mfc140", "??5CArchive@@QAEAAV0@AA_K@Z", 1)
    ARGENTRY("mfc140u", "??5CArchive@@QEAAAEAV0@AEA_K@Z", 1)
    ARGENTRY("mfc140u", "??5CArchive@@QAEAAV0@AA_K@Z", 1)
    ARGENTRY("mfc140", "??5CArchive@@QEAAAEAV0@AEAV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140", "??5CArchive@@QAEAAV0@AAV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140u", "??5CArchive@@QEAAAEAV0@AEAV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140u", "??5CArchive@@QAEAAV0@AAV?$CStringT@DU?$StrTraitMFC_DLL@DU?$ChTraitsCRT@D@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140", "??5CArchive@@QEAAAEAV0@AEAV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140", "??5CArchive@@QAEAAV0@AAV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140u", "??5CArchive@@QEAAAEAV0@AEAV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140u", "??5CArchive@@QAEAAV0@AAV?$CStringT@_WU?$StrTraitMFC_DLL@_WU?$ChTraitsCRT@_W@ATL@@@ATL@@@ATL@@@Z", 1)
    ARGENTRY("mfc140", "?AfxGetMainWnd@@YAPEAVCWnd@@XZ", 0)
    ARGENTRY("mfc140", "?AfxGetMainWnd@@YAPAVCWnd@@XZ", 0)
    ARGENTRY("mfc140u", "?AfxGetMainWnd@@YAPEAVCWnd@@XZ", 0)
    ARGENTRY("mfc140u", "?AfxGetMainWnd@@YAPAVCWnd@@XZ", 0)
    ARGENTRY("mfc140", "?AfxThrowFileException@@YAXHJPEBD@Z", 3)
    ARGENTRY("mfc140", "?AfxThrowFileException@@YAXHJPBD@Z", 3)
    ARGENTRY("mfc140u", "?AfxThrowFileException@@YAXHJPEB_W@Z", 3)
    ARGENTRY("mfc140u", "?AfxThrowFileException@@YAXHJPB_W@Z", 3)
    ARGENTRY("mfc140", "?AfxThrowArchiveException@@YAXHPEBD@Z", 2)
    ARGENTRY("mfc140", "?AfxThrowArchiveException@@YAXHPBD@Z", 2)
    ARGENTRY("mfc140u", "?AfxThrowArchiveException@@YAXHPEB_W@Z", 2)
    ARGENTRY("mfc140u", "?AfxThrowArchiveException@@YAXHPB_W@Z", 2)
    ARGENTRY("mfc140", "?AfxThrowUserException@@YAXXZ", 0)
    ARGENTRY("mfc140u", "?AfxThrowUserException@@YAXXZ", 0)
    ARGENTRY("mfc140", "?AfxThrowInvalidArgException@@YAXXZ", 0)
    ARGENTRY("mfc140u", "?AfxThrowInvalidArgException@@YAXXZ", 0)

    // kernel32
    if (strcasecmp(module, "kernel32.dll") == 0 || strcasecmp(module, "kernel32") == 0) {
        if (strcmp(symbol, "GetModuleHandleA") == 0) return 1;
        if (strcmp(symbol, "GetModuleHandleW") == 0) return 1;
        if (strcmp(symbol, "GetProcAddress") == 0) return 2;
        if (strcmp(symbol, "LoadLibraryA") == 0) return 1;
        if (strcmp(symbol, "LoadLibraryW") == 0) return 1;
        if (strcmp(symbol, "LoadLibraryExA") == 0) return 3;
        if (strcmp(symbol, "LoadLibraryExW") == 0) return 3;
        if (strcmp(symbol, "FreeLibrary") == 0) return 1;
        if (strcmp(symbol, "CreateFileA") == 0) return 7;
        if (strcmp(symbol, "CreateFileW") == 0) return 7;
        if (strcmp(symbol, "ReadFile") == 0) return 5;
        if (strcmp(symbol, "WriteFile") == 0) return 5;
        if (strcmp(symbol, "CloseHandle") == 0) return 1;
        if (strcmp(symbol, "GetFileSize") == 0) return 2;
        if (strcmp(symbol, "GetFileSizeEx") == 0) return 2;
        if (strcmp(symbol, "SetFilePointer") == 0) return 4;
        if (strcmp(symbol, "SetFilePointerEx") == 0) return 4;
        if (strcmp(symbol, "VirtualAlloc") == 0) return 4;
        if (strcmp(symbol, "VirtualFree") == 0) return 3;
        if (strcmp(symbol, "VirtualProtect") == 0) return 4;
        if (strcmp(symbol, "HeapAlloc") == 0) return 3;
        if (strcmp(symbol, "HeapFree") == 0) return 3;
        if (strcmp(symbol, "HeapCreate") == 0) return 3;
        if (strcmp(symbol, "GetLastError") == 0) return 0;
        if (strcmp(symbol, "SetLastError") == 0) return 1;
        if (strcmp(symbol, "GetCommandLineA") == 0) return 0;
        if (strcmp(symbol, "GetCommandLineW") == 0) return 0;
        if (strcmp(symbol, "ExitProcess") == 0) return 1;
        if (strcmp(symbol, "GetCurrentProcess") == 0) return 0;
        if (strcmp(symbol, "GetCurrentThread") == 0) return 0;
        if (strcmp(symbol, "GetCurrentThreadId") == 0) return 0;
        if (strcmp(symbol, "Sleep") == 0) return 1;
        if (strcmp(symbol, "GetTickCount") == 0) return 0;
        if (strcmp(symbol, "QueryPerformanceCounter") == 0) return 1;
        if (strcmp(symbol, "QueryPerformanceFrequency") == 0) return 1;
        if (strcmp(symbol, "InitializeCriticalSection") == 0) return 1;
        if (strcmp(symbol, "EnterCriticalSection") == 0) return 1;
        if (strcmp(symbol, "LeaveCriticalSection") == 0) return 1;
        if (strcmp(symbol, "DeleteCriticalSection") == 0) return 1;
        if (strcmp(symbol, "CreateEventA") == 0) return 4;
        if (strcmp(symbol, "CreateEventW") == 0) return 4;
        if (strcmp(symbol, "SetEvent") == 0) return 1;
        if (strcmp(symbol, "WaitForSingleObject") == 0) return 2;
        if (strcmp(symbol, "WaitForMultipleObjects") == 0) return 4;
        if (strcmp(symbol, "CreateThread") == 0) return 6;
        if (strcmp(symbol, "GetModuleFileNameA") == 0) return 3;
        if (strcmp(symbol, "GetModuleFileNameW") == 0) return 3;
        if (strcmp(symbol, "GetEnvironmentVariableA") == 0) return 3;
        if (strcmp(symbol, "GetEnvironmentVariableW") == 0) return 3;
        if (strcmp(symbol, "SetEnvironmentVariableA") == 0) return 2;
        if (strcmp(symbol, "MultiByteToWideChar") == 0) return 6;
        if (strcmp(symbol, "WideCharToMultiByte") == 0) return 8;
        if (strcmp(symbol, "GetStdHandle") == 0) return 1;
        if (strcmp(symbol, "WriteConsoleA") == 0) return 5;
        if (strcmp(symbol, "WriteConsoleW") == 0) return 5;
        if (strcmp(symbol, "GetConsoleMode") == 0) return 2;
        if (strcmp(symbol, "SetConsoleMode") == 0) return 2;
        if (strcmp(symbol, "GetSystemInfo") == 0) return 1;
        if (strcmp(symbol, "GetVersionExA") == 0) return 1;
        if (strcmp(symbol, "GetVersionExW") == 0) return 1;
        if (strcmp(symbol, "IsDebuggerPresent") == 0) return 0;
        if (strcmp(symbol, "OutputDebugStringA") == 0) return 1;
        if (strcmp(symbol, "OutputDebugStringW") == 0) return 1;
        if (strcmp(symbol, "RaiseException") == 0) return 4;
        if (strcmp(symbol, "UnhandledExceptionFilter") == 0) return 1;
        if (strcmp(symbol, "SetUnhandledExceptionFilter") == 0) return 1;
        if (strcmp(symbol, "TerminateProcess") == 0) return 2;
        if (strcmp(symbol, "GetProcessHeap") == 0) return 0;
        if (strcmp(symbol, "RtlMoveMemory") == 0) return 3;
        if (strcmp(symbol, "RtlZeroMemory") == 0) return 2;
        if (strcmp(symbol, "RtlFillMemory") == 0) return 3;
    }

    // user32
    if (strcasecmp(module, "user32.dll") == 0 || strcasecmp(module, "user32") == 0) {
        if (strcmp(symbol, "MessageBoxA") == 0) return 4;
        if (strcmp(symbol, "MessageBoxW") == 0) return 4;
        if (strcmp(symbol, "RegisterClassA") == 0) return 1;
        if (strcmp(symbol, "RegisterClassW") == 0) return 1;
        if (strcmp(symbol, "RegisterClassExA") == 0) return 1;
        if (strcmp(symbol, "RegisterClassExW") == 0) return 1;
        if (strcmp(symbol, "CreateWindowExA") == 0) return 12;
        if (strcmp(symbol, "CreateWindowExW") == 0) return 12;
        if (strcmp(symbol, "DestroyWindow") == 0) return 1;
        if (strcmp(symbol, "ShowWindow") == 0) return 2;
        if (strcmp(symbol, "UpdateWindow") == 0) return 1;
        if (strcmp(symbol, "GetMessageA") == 0) return 4;
        if (strcmp(symbol, "GetMessageW") == 0) return 4;
        if (strcmp(symbol, "PeekMessageA") == 0) return 5;
        if (strcmp(symbol, "PeekMessageW") == 0) return 5;
        if (strcmp(symbol, "TranslateMessage") == 0) return 1;
        if (strcmp(symbol, "DispatchMessageA") == 0) return 1;
        if (strcmp(symbol, "DispatchMessageW") == 0) return 1;
        if (strcmp(symbol, "DefWindowProcA") == 0) return 4;
        if (strcmp(symbol, "DefWindowProcW") == 0) return 4;
        if (strcmp(symbol, "PostQuitMessage") == 0) return 1;
        if (strcmp(symbol, "MsgWaitForMultipleObjects") == 0) return 5;
        if (strcmp(symbol, "MsgWaitForMultipleObjectsEx") == 0) return 5;
        if (strcmp(symbol, "LoadIconA") == 0) return 2;
        if (strcmp(symbol, "LoadIconW") == 0) return 2;
        if (strcmp(symbol, "LoadCursorA") == 0) return 2;
        if (strcmp(symbol, "LoadCursorW") == 0) return 2;
        if (strcmp(symbol, "GetDC") == 0) return 1;
        if (strcmp(symbol, "ReleaseDC") == 0) return 2;
        if (strcmp(symbol, "BeginPaint") == 0) return 2;
        if (strcmp(symbol, "EndPaint") == 0) return 2;
        if (strcmp(symbol, "GetClientRect") == 0) return 2;
        if (strcmp(symbol, "GetWindowRect") == 0) return 2;
        if (strcmp(symbol, "SetWindowTextA") == 0) return 2;
        if (strcmp(symbol, "SetWindowTextW") == 0) return 2;
        if (strcmp(symbol, "GetWindowTextA") == 0) return 3;
        if (strcmp(symbol, "GetWindowTextW") == 0) return 3;
        if (strcmp(symbol, "InvalidateRect") == 0) return 3;
        if (strcmp(symbol, "GetSystemMetrics") == 0) return 1;
    }

    // gdi32
    if (strcasecmp(module, "gdi32.dll") == 0 || strcasecmp(module, "gdi32") == 0) {
        if (strcmp(symbol, "CreateCompatibleDC") == 0) return 1;
        if (strcmp(symbol, "DeleteDC") == 0) return 1;
        if (strcmp(symbol, "SelectObject") == 0) return 2;
        if (strcmp(symbol, "DeleteObject") == 0) return 1;
        if (strcmp(symbol, "CreateSolidBrush") == 0) return 1;
        if (strcmp(symbol, "CreatePen") == 0) return 3;
        if (strcmp(symbol, "TextOutA") == 0) return 5;
        if (strcmp(symbol, "TextOutW") == 0) return 5;
        if (strcmp(symbol, "BitBlt") == 0) return 9;
        if (strcmp(symbol, "StretchBlt") == 0) return 11;
        if (strcmp(symbol, "GetStockObject") == 0) return 1;
        if (strcmp(symbol, "SetBkMode") == 0) return 2;
        if (strcmp(symbol, "GetBkMode") == 0) return 1;
        if (strcmp(symbol, "SetTextColor") == 0) return 2;
        if (strcmp(symbol, "SetBkColor") == 0) return 2;
        if (strcmp(symbol, "SetTextAlign") == 0) return 2;
        if (strcmp(symbol, "GetTextAlign") == 0) return 1;
        if (strcmp(symbol, "GetCurrentObject") == 0) return 2;
        if (strcmp(symbol, "GetTextExtentPointA") == 0) return 4;
        if (strcmp(symbol, "GetTextExtentPointW") == 0) return 4;
        if (strcmp(symbol, "GetTextExtentExPointA") == 0) return 7;
        if (strcmp(symbol, "GetTextExtentExPointW") == 0) return 7;
        if (strcmp(symbol, "GetCharWidth32A") == 0) return 4;
        if (strcmp(symbol, "GetCharWidth32W") == 0) return 4;
        if (strcmp(symbol, "GetCharWidthA") == 0) return 4;
        if (strcmp(symbol, "GetCharWidthW") == 0) return 4;
        if (strcmp(symbol, "GetCharABCWidthsFloatA") == 0) return 4;
        if (strcmp(symbol, "GetCharABCWidthsFloatW") == 0) return 4;
        if (strcmp(symbol, "GetCharacterPlacementW") == 0) return 6;
        if (strcmp(symbol, "TranslateCharsetInfo") == 0) return 3;
        if (strcmp(symbol, "IntersectClipRect") == 0) return 5;
        if (strcmp(symbol, "ExcludeClipRect") == 0) return 5;
        if (strcmp(symbol, "UnrealizeObject") == 0) return 1;
        if (strcmp(symbol, "UpdateColors") == 0) return 1;
        if (strcmp(symbol, "ExtTextOutA") == 0) return 8;
        if (strcmp(symbol, "GetOutlineTextMetricsA") == 0) return 3;
        if (strcmp(symbol, "SetDCBrushColor") == 0) return 2;
        if (strcmp(symbol, "SetDCPenColor") == 0) return 2;
    }

    // advapi32
    if (strcasecmp(module, "advapi32.dll") == 0 || strcasecmp(module, "advapi32") == 0) {
        if (strcmp(symbol, "RegOpenKeyExA") == 0) return 5;
        if (strcmp(symbol, "RegOpenKeyExW") == 0) return 5;
        if (strcmp(symbol, "RegQueryValueExA") == 0) return 6;
        if (strcmp(symbol, "RegQueryValueExW") == 0) return 6;
        if (strcmp(symbol, "RegCloseKey") == 0) return 1;
        if (strcmp(symbol, "RegCreateKeyExA") == 0) return 9;
        if (strcmp(symbol, "RegCreateKeyExW") == 0) return 9;
    }

    // ole32
    if (strcasecmp(module, "ole32.dll") == 0 || strcasecmp(module, "ole32") == 0) {
        if (strcmp(symbol, "CoInitialize") == 0) return 1;
        if (strcmp(symbol, "CoInitializeEx") == 0) return 2;
        if (strcmp(symbol, "CoUninitialize") == 0) return 0;
        if (strcmp(symbol, "CoCreateInstance") == 0) return 5;
    }

    // winmm
    if (strcasecmp(module, "winmm.dll") == 0 || strcasecmp(module, "winmm") == 0) {
        if (strcmp(symbol, "timeBeginPeriod") == 0) return 1;
        if (strcmp(symbol, "timeEndPeriod") == 0) return 1;
        if (strcmp(symbol, "timeGetTime") == 0) return 0;
    }

    // d3d9
    if (strcasecmp(module, "d3d9.dll") == 0 || strcasecmp(module, "d3d9") == 0) {
        if (strcmp(symbol, "Direct3DCreate9") == 0) return 1;
    }

    // Oodle (oo2core_{1..9}_win32/win64.dll)
    if (strncasecmp(module, "oo2core", 7) == 0) {
        if (strcmp(symbol, "OodleLZ_Decompress") == 0) return 14;
        if (strcmp(symbol, "OodleLZ_GetCompressedBufferSizeNeeded") == 0) return 2;
        if (strcmp(symbol, "OodleLZ_GetDecodeBufferSize") == 0) return 3;
        if (strcmp(symbol, "OodleLZ_GetCompressedStepForRawStep") == 0) return 7;
        if (strcmp(symbol, "Oodle_GetConfigValues") == 0) return 1;
        if (strcmp(symbol, "Oodle_SetConfigValues") == 0) return 1;
        if (strcmp(symbol, "Oodle_GetErrorHandler") == 0) return 0;
        if (strcmp(symbol, "Oodle_SetErrorHandler") == 0) return 1;
        if (strcmp(symbol, "OodlePlugins_SetAssertion") == 0) return 1;
        if (strcmp(symbol, "OodlePlugins_SetPrintf") == 0) return 1;
    }

    // ntdll object info
    if (strcasecmp(module, "ntdll.dll") == 0 || strcasecmp(module, "ntdll") == 0) {
        if (strcmp(symbol, "NtQueryObject") == 0 || strcmp(symbol, "ZwQueryObject") == 0) return 5;
        if (strcmp(symbol, "NtSetInformationObject") == 0 || strcmp(symbol, "ZwSetInformationObject") == 0) return 4;
    }

    // Registry apiset aliases (registered from bridge_reg.cpp k_advapi32_fns).
    // Only answer when advapi32 knows the symbol; otherwise fall through to the
    // generated table, which also folds the apiset onto advapi32.
    if (strncasecmp(module, "api-ms-win-core-registry-", 25) == 0) {
        int n = lookup_arg_count("advapi32", symbol);
        if (n >= 0) return n;
    }

    // D3DX9 version aliases (d3dx9_30..42 share d3dx9_43 exports).
    if (strncasecmp(module, "d3dx9_", 6) == 0 && !mod_eq(module, "d3dx9_43")) {
        int n = lookup_arg_count("d3dx9_43", symbol);
        if (n >= 0) return n;
    }

    // Extended PE32 / game / Win32 exports covered by bridges or special_import.
    static const arg_ent k_extra_args[] = {
        {"avrt","AvQuerySystemResponsiveness",2},
        {"avrt","AvSetMmMaxThreadCharacteristicsA",3},
        {"avrt","AvSetMmMaxThreadCharacteristicsW",3},
        {"ksuser","KsCreateAllocator",3},{"ksuser","KsCreateClock",3},
        {"ksuser","KsCreatePin",4},{"ksuser","KsCreateTopologyNode",3},
        // MSVC CRT / UCRT / VCRuntime / MSVCP140 C exports & special_import
        {"msvcrt","_vsnprintf_s",5},{"msvcrt","strcpy_s",3},{"msvcrt","strncpy_s",4},
        {"msvcrt","clearerr",1},{"msvcrt","ferror",1},{"msvcrt","fopen_s",3},
        {"msvcrt","_byteswap_ushort",1},{"msvcrt","_byteswap_ulong",1},
        {"msvcrt","_byteswap_uint64",2},{"msvcrt","_rotl64",3},{"msvcrt","_rotr64",3},
        {"msvcrt","_rotl",2},{"msvcrt","_rotr",2},{"msvcrt","_lrotl",2},{"msvcrt","_lrotr",2},
        {"msvcrt","_CIexp",0},{"msvcrt","_CIlog",0},{"msvcrt","_CIlog10",0},
        {"msvcrt","_CIatan",0},{"msvcrt","_CIcos",0},{"msvcrt","_CIasin",0},
        {"msvcrt","_CIsin",0},{"msvcrt","_CIatan2",0},{"msvcrt","_CIacos",0},
        {"msvcrt","_CIfmod",0},{"msvcrt","_CIsqrt",0},{"msvcrt","_CIpow",0},
        {"msvcrt","_CItan",0},{"msvcrt","_CIsinh",0},{"msvcrt","_CIcosh",0},
        {"msvcrt","_CItanh",0},
        {"msvcrt","_libm_sse2_sqrt_precise",0},{"msvcrt","_libm_sse2_pow_precise",0},
        {"msvcrt","_libm_sse2_sin_precise",0},{"msvcrt","_libm_sse2_cos_precise",0},
        {"msvcrt","_libm_sse2_tan_precise",0},{"msvcrt","_libm_sse2_asin_precise",0},
        {"msvcrt","_libm_sse2_acos_precise",0},{"msvcrt","_libm_sse2_atan_precise",0},
        {"msvcrt","_libm_sse2_atan2_precise",0},{"msvcrt","_libm_sse2_exp_precise",0},
        {"msvcrt","_libm_sse2_log_precise",0},{"msvcrt","_libm_sse2_log10_precise",0},
        {"msvcrt","_libm_sse2_fmod_precise",0},
        {"msvcrt","__libm_sse2_acos",0},{"msvcrt","__libm_sse2_acosf",0},
        {"msvcrt","__libm_sse2_asin",0},{"msvcrt","__libm_sse2_asinf",0},
        {"msvcrt","__libm_sse2_atan",0},{"msvcrt","__libm_sse2_atan2",0},
        {"msvcrt","__libm_sse2_atan2f",0},{"msvcrt","__libm_sse2_atanf",0},
        {"msvcrt","__libm_sse2_cos",0},{"msvcrt","__libm_sse2_cosf",0},
        {"msvcrt","__libm_sse2_exp",0},{"msvcrt","__libm_sse2_expf",0},
        {"msvcrt","__libm_sse2_fmod",0},{"msvcrt","__libm_sse2_fmodf",0},
        {"msvcrt","__libm_sse2_log",0},{"msvcrt","__libm_sse2_logf",0},
        {"msvcrt","__libm_sse2_log10",0},{"msvcrt","__libm_sse2_log10f",0},
        {"msvcrt","__libm_sse2_pow",0},{"msvcrt","__libm_sse2_powf",0},
        {"msvcrt","__libm_sse2_sin",0},{"msvcrt","__libm_sse2_sinf",0},
        {"msvcrt","__libm_sse2_sqrt",0},{"msvcrt","__libm_sse2_sqrtf",0},
        {"msvcrt","__libm_sse2_tan",0},{"msvcrt","__libm_sse2_tanf",0},
        {"msvcrt","_setjmp",1},{"msvcrt","_setjmp3",2},{"msvcrt","longjmp",2},
        {"msvcrt","_malloc_crt",1},{"msvcrt","_initterm",2},{"msvcrt","_initterm_e",2},
        {"msvcrt","_initialize_onexit_table",1},{"msvcrt","_register_onexit_function",2},
        {"msvcrt","_execute_onexit_table",1},{"msvcrt","atexit",1},
        {"msvcrt","_onexit",1},{"msvcrt","_crt_atexit",1},
        {"msvcrt","_configure_narrow_argv",1},{"msvcrt","_configure_wide_argv",1},
        {"msvcrt","_get_initial_narrow_environment",0},{"msvcrt","_get_initial_wide_environment",0},
        {"msvcrt","__getmainargs",5},{"msvcrt","__wgetmainargs",5},
        {"msvcrt","__p___argc",0},{"msvcrt","__p___argv",0},{"msvcrt","__p___wargv",0},
        {"msvcrt","__p__environ",0},{"msvcrt","__p__wenviron",0},{"msvcrt","__p___initenv",0},
        {"msvcrt","__p__fmode",0},{"msvcrt","__p__commode",0},{"msvcrt","__p__acmdln",0},
        {"msvcrt","_adjust_fdiv",0},{"msvcrt","_ftol",0},{"msvcrt","_ftol2",0},{"msvcrt","_ftol2_sse",0},{"msvcr100","_ftol",0},{"msvcr100","_ftol2",0},{"msvcr100","_ftol2_sse",0},{"msvcr120","_ftol",0},{"msvcr120","_ftol2",0},{"msvcr120","_ftol2_sse",0},
        {"msvcrt","___lc_codepage_func",0},
        {"msvcrt","_get_narrow_winmain_command_line",0},
        {"msvcrt","_get_wide_winmain_command_line",0},
        {"msvcrt","__set_app_type",1},{"msvcrt","__setusermatherr",1},
        {"msvcrt","_controlfp",2},{"msvcrt","_controlfp_s",3},
        {"msvcrt","_set_new_mode",1},{"msvcrt","_lock",1},{"msvcrt","_unlock",1},
        {"msvcrt","_dup",1},
        {"msvcr120","_set_invalid_parameter_handler",1},{"msvcr120","_set_abort_behavior",2},
        {"msvcr120","?_set_new_mode@@YAHH@Z",1},{"msvcr120","?_set_new_handler@@YAP6AHI@ZP6AHI@Z@Z",1},
        {"msvcr120","memcpy_s",4},{"msvcr120","wcscat_s",3},
        {"msvcp120","?_Syserror_map@std@@YAPBDH@Z",1},{"msvcp120","?_Winerror_map@std@@YAPBDH@Z",1},
        {"msvcp120","?_Orphan_all@_Container_base0@std@@QAEXXZ",0},
        {"msvcp120","?_Swap_all@_Container_base0@std@@QAEXAAU12@@Z",1},
        {"msvcp120","??0id@locale@std@@QAE@I@Z",1},
        {"msvcr100","_mbsnbcpy_s",4},{"msvcr100","_mbsstr",2},{"msvcr100","mbstowcs_s",5},
        {"msvcr100","??8type_info@@QBE_NABV0@@Z",1},{"msvcr100","_ui64toa",4},
        {"msvcr100","strtok",2},{"msvcr100","printf_s",1},{"msvcr100","_difftime64",4},
        {"msvcp100","?_Orphan_all@_Container_base0@std@@QAEXXZ",0},
        {"msvcp100","??0_Container_base12@std@@QAE@XZ",0},{"msvcp100","??1_Container_base12@std@@QAE@XZ",0},
        {"msvcp100","?max@?$numeric_limits@I@std@@SAIXZ",0},{"msvcp100","?max@?$numeric_limits@M@std@@SAMXZ",0},
        {"msvcp100","?setf@ios_base@std@@QAEHH@Z",1},
        {"msvcp100","?setp@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEXPAD0@Z",2},
        {"msvcp100","?pbump@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEXH@Z",1},
        {"msvcp100","?pptr@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IBEPADXZ",0},
        // Run 377: Batman msvcp100 iostream set (thiscall stack words;
        // iostream ctor carries the hidden vbtable word, msvcp140
        // precedent above; _J counts are 2 words).
        {"msvcp100","??0?$basic_ios@DU?$char_traits@D@std@@@std@@IAE@XZ",0},
        {"msvcp100","??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z",2},
        {"msvcp100","??0?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAE@XZ",0},
        {"msvcp100","??1?$basic_ios@DU?$char_traits@D@std@@@std@@UAE@XZ",0},
        {"msvcp100","??1?$basic_iostream@DU?$char_traits@D@std@@@std@@UAE@XZ",0},
        {"msvcp100","??1?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAE@XZ",0},
        {"msvcp100","??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@H@Z",1},
        {"msvcp100","??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@I@Z",1},
        {"msvcp100","??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@P6AAAV01@AAV01@@Z@Z",1},
        {"msvcp100","?_Ios_base_dtor@ios_base@std@@CAXPAV12@@Z",1},
        {"msvcp100","?_Lock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAEXXZ",0},
        {"msvcp100","?_Osfx@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEXXZ",0},
        {"msvcp100","?_Pninc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEPADXZ",0},
        {"msvcp100","?_Unlock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAEXXZ",0},
        {"msvcp100","?endl@std@@YAAAV?$basic_ostream@DU?$char_traits@D@std@@@1@AAV21@@Z",1},
        {"msvcp100","?flush@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV12@XZ",0},
        {"msvcp100","?imbue@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEXABVlocale@2@@Z",1},
        {"msvcp100","?setbuf@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEPAV12@PAD_J@Z",3},
        {"msvcp100","?setg@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEXPAD00@Z",3},
        {"msvcp100","?setstate@?$basic_ios@DU?$char_traits@D@std@@@std@@QAEXH_N@Z",2},
        {"msvcp100","?showmanyc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE_JXZ",0},
        {"msvcp100","?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHD@Z",1},
        {"msvcp100","?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAE_JPBD_J@Z",3},
        {"msvcp100","?sync@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHXZ",0},
        {"msvcp100","?uflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHXZ",0},
        {"msvcp100","?uncaught_exception@std@@YA_NXZ",0},
        {"msvcp100","?xsgetn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE_JPAD_J@Z",3},
        {"msvcp100","?xsputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE_JPBD_J@Z",3},
        // Run 404: Alan Wake's American Nightmare msvcp100 surface
        {"msvcp100","??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z",3},
        {"msvcp100","?_Decref@facet@locale@std@@QAEPAV123@XZ",0},
        {"msvcp100","?_Incref@facet@locale@std@@QAEXXZ",0},
        {"msvcp100","?_Getgloballocale@locale@std@@CAPAV_Locimp@12@XZ",0},
        {"msvcp100","?always_noconv@codecvt_base@std@@QBE_NXZ",0},
        {"msvcp100","?_Getcat@?$codecvt@DDH@std@@SAIPAPBVfacet@locale@2@PBV42@@Z",2},
        {"msvcp100","??1_Lockit@std@@QAE@XZ",0},
        {"msvcp100","?_Fiopen@std@@YAPAU_iobuf@@PBDHH@Z",3},
        {"msvcp100","?in@?$codecvt@DDH@std@@QBEHAAHPBD1AAPBDPAD3AAPAD@Z",7},
        {"msvcp100","?unshift@?$codecvt@DDH@std@@QBEHAAHPAD1AAPAD@Z",4},
        {"msvcp100","?out@?$codecvt@DDH@std@@QBEHAAHPBD1AAPBDPAD3AAPAD@Z",7},
        {"msvcp100","?_Init@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEXXZ",0},
        {"msvcp100","?getloc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QBE?AVlocale@2@XZ",1},
        {"msvcp100","?clear@?$basic_ios@DU?$char_traits@D@std@@@std@@QAEXH_N@Z",2},
        // Run 422: msvcp80 (VS2005) - GHWT_Definitive imports 48 names and
        // the lane had no arity entry for any of them, so every thiscall
        // fell back to the 4-argument guess and popped the wrong stack.
        // Words listed are the STACK dwords (thiscall `this` lives in ECX,
        // a return-by-value hidden pointer is one stack word).
        {"msvcp80","?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHD@Z",1},
        {"msvcp80","?flags@ios_base@std@@QBEHXZ",0},
        {"msvcp80","?width@ios_base@std@@QBEHXZ",0},
        {"msvcp80","?length@?$char_traits@D@std@@SAIPBD@Z",1},
        {"msvcp80","??_D?$basic_ostringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEXXZ",0},
        {"msvcp80","?str@?$basic_ostringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBE?AV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@2@XZ",1},
        {"msvcp80","??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@H@Z",1},
        {"msvcp80","??$?6DU?$char_traits@D@std@@V?$allocator@D@1@@std@@YAAAV?$basic_ostream@DU?$char_traits@D@std@@@0@AAV10@ABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@1@@0@@Z",2},
        {"msvcp80","??0?$basic_ostringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@H@Z",1},
        {"msvcp80","??_D?$basic_istringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEXXZ",0},
        {"msvcp80","?clear@?$basic_ios@DU?$char_traits@D@std@@@std@@QAEXH_N@Z",2},
        {"msvcp80","??5?$basic_istream@DU?$char_traits@D@std@@@std@@QAEAAV01@AAH@Z",1},
        {"msvcp80","??Bios_base@std@@QBEPAXXZ",0},
        {"msvcp80","??$?5DU?$char_traits@D@std@@V?$allocator@D@1@@std@@YAAAV?$basic_istream@DU?$char_traits@D@std@@@0@AAV10@AAV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@1@@0@@Z",2},
        {"msvcp80","?str@?$basic_istringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEXABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@2@@Z",1},
        {"msvcp80","??0?$basic_istringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@H@Z",1},
        {"msvcp80","??$?MDU?$char_traits@D@std@@V?$allocator@D@1@@std@@YA_NABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@1@@0@0@Z",2},
        {"msvcp80","??A?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEABDI@Z",1},
        {"msvcp80","?swap@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEXAAV12@@Z",1},
        {"msvcp80","?append@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@PBD@Z",1},
        {"msvcp80","?append@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@ABV12@@Z",1},
        {"msvcp80","?size@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIXZ",0},
        {"msvcp80","?find@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIABV12@I@Z",2},
        {"msvcp80","??Y?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV01@D@Z",1},
        {"msvcp80","??Y?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV01@PBD@Z",1},
        {"msvcp80","??4?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV01@PBD@Z",1},
        {"msvcp80","??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@XZ",0},
        {"msvcp80","?find@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIPBDI@Z",2},
        {"msvcp80","??4?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV01@ABV01@@Z",1},
        {"msvcp80","?rfind@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIDI@Z",2},
        {"msvcp80","?resize@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEXI@Z",1},
        {"msvcp80","??A?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAADI@Z",1},
        {"msvcp80","??$?8DU?$char_traits@D@std@@V?$allocator@D@1@@std@@YA_NABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@1@@0@0@Z",2},
        {"msvcp80","?eof@?$char_traits@D@std@@SAHXZ",0},
        {"msvcp80","??4?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAEAAV01@ABV01@@Z",1},
        {"msvcp80","?_Myptr@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@IAEPA_WXZ",0},
        {"msvcp80","??0?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE@ABV01@@Z",1},
        {"msvcp80","?swap@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAEXAAV12@@Z",1},
        {"msvcp80","??$?8_WU?$char_traits@_W@std@@V?$allocator@_W@1@@std@@YA_NABV?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@1@@0@0@Z",2},
        {"msvcp80","?find@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QBEIABV12@I@Z",2},
        {"msvcp80","?erase@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAEAAV12@II@Z",2},
        {"msvcp80","?substr@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QBE?AV12@II@Z",3},
        {"msvcp80","?npos@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@2IB",0},
        {"msvcp80","?find@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QBEIPB_WI@Z",2},
        {"msvcp80","?end@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE?AV?$_String_iterator@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@2@XZ",1},
        {"msvcp80","?begin@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE?AV?$_String_iterator@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@2@XZ",1},
        {"msvcp80","??0?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE@PB_W@Z",1},
        {"msvcp80","?_Lock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEXXZ",0},
        // Run 423: vccorlib110 (WinRT C++/CX) - ilomilo-plus imports 48 names
        // and the lane had no arity entry for any of them, so each call fell
        // back to the 4-argument guess and popped the wrong stack. Words are
        // the STACK dwords (thiscall `this` lives in ECX; an 8-byte struct is
        // two stack words; a return-by-value struct fits EDX:EAX and adds no
        // word). The three telemetry-truncated names use their full standard
        // forms.
        {"vccorlib110","?__abi_WinRTraiseAccessDeniedException@@YGXXZ",0},
        {"vccorlib110","?__abi_WinRTraiseOutOfMemoryException@@YGXXZ",0},
        {"vccorlib110","?__abi_WinRTraiseCOMException@@YGXJ@Z",1},
        {"vccorlib110","?__abi_WinRTraiseNullReferenceException@@YGXXZ",0},
        {"vccorlib110","?__abi_WinRTraiseWrongThreadException@@YGXXZ",0},
        {"vccorlib110","?__abi_WinRTraiseOutOfBoundsException@@YGXXZ",0},
        {"vccorlib110","?__abi_WinRTraiseDisconnectedException@@YGXXZ",0},
        {"vccorlib110","?__abi_WinRTraiseNotImplementedException@@YGXXZ",0},
        {"vccorlib110","?__abi_FailFast@@YGXXZ",0},
        {"vccorlib110","?__abi_WinRTraiseClassNotRegisteredException@@YGXXZ",0},
        {"vccorlib110","?__abi_WinRTraiseInvalidCastException@@YGXXZ",0},
        {"vccorlib110","?__abi_WinRTraiseOperationCanceledException@@YGXXZ",0},
        {"vccorlib110","?__abi_WinRTraiseChangedStateException@@YGXXZ",0},
        {"vccorlib110","?__abi_WinRTraiseFailureException@@YGXXZ",0},
        {"vccorlib110","?__abi_WinRTraiseInvalidArgumentException@@YGXXZ",0},
        {"vccorlib110","?__abi_WinRTraiseObjectDisposedException@@YGXXZ",0},
        {"vccorlib110","??0Object@Platform@@Q$AAA@XZ",0},
        {"vccorlib110","??0Delegate@Platform@@Q$AAA@XZ",0},
        {"vccorlib110","??0FailureException@Platform@@Q$AAA@XZ",0},
        {"vccorlib110","??0OutOfMemoryException@Platform@@Q$AAA@XZ",0},
        {"vccorlib110","??0DisconnectedException@Platform@@Q$AAA@XZ",0},
        {"vccorlib110","??0ChangedStateException@Platform@@Q$AAA@XZ",0},
        {"vccorlib110","??0NullReferenceException@Platform@@Q$AAA@XZ",0},
        {"vccorlib110","??0OutOfBoundsException@Platform@@Q$AAA@XZ",0},
        {"vccorlib110","?Allocate@Heap@Details@Platform@@SAPAXI@Z",1},
        {"vccorlib110","?AllocateException@Heap@Details@Platform@@SAPAXI@Z",1},
        {"vccorlib110","?Free@Heap@Details@Platform@@SAXPAX@Z",1},
        {"vccorlib110","?FreeException@Heap@Details@Platform@@SAXPAX@Z",1},
        {"vccorlib110","?EventSourceInitialize@Details@Platform@@YGXPAPAX@Z",1},
        {"vccorlib110","?EventSourceUninitialize@Details@Platform@@YGXPAPAX@Z",1},
        {"vccorlib110","?EventSourceGetTargetArray@Details@Platform@@YGPAXPAXPAUEventLock@12@@Z",2},
        {"vccorlib110","?EventSourceGetTargetArraySize@Details@Platform@@YGIPAX@Z",1},
        {"vccorlib110","?EventSourceGetTargetArrayEvent@Details@Platform@@YGPAXPAXI@Z",2},
        // source slot, target, EventLock -- token returns in EDX:EAX
        {"vccorlib110","?EventSourceAdd@Details@Platform@@YG?AVEventRegistrationToken@Foundation@Windows@@PAPAXPAXPAUEventLock@12@@Z",3},
        // source slot, EventLock, EventRegistrationToken (8 bytes / 2 words)
        {"vccorlib110","?EventSourceRemove@Details@Platform@@YGXPAPAXPAUEventLock@12@VEventRegistrationToken@Foundation@Windows@@@Z",4},
        {"vccorlib110","?CreateException@Exception@Platform@@SAP$AAV12@H@Z",1},
        {"vccorlib110","?ReCreateException@Exception@Platform@@SAP$AAV12@H@Z",1},
        {"vccorlib110","?ReCreateFromException@Details@Platform@@YGJP$AAVException@2@@Z",1},
        {"vccorlib110","?get@Message@Exception@Platform@@Q$AAAP$AAVString@3@XZ",0},
        {"vccorlib110","?__abi_cast_String_to_Object@__abi_details@@YGP$AAVObject@Platform@@P$AAVString@2@@Z",1},
        // bool throw-if-not-string, Object^
        {"vccorlib110","?__abi_cast_Object_to_String@__abi_details@@YGP$AAVString@Platform@@_NP$AAVObject@2@@Z",2},
        {"vccorlib110","?ToString@int32@default@@QAAP$AAVString@Platform@@XZ",0},
        {"vccorlib110","?__abi_ObjectToString@__abi_details@@YGP$AAVString@Platform@@P$AAVObject@3@_N@Z",2},
        {"vccorlib110","?__abi_make_type_id@@YGP$AAVType@Platform@@ABU__abi_type_descriptor@@@Z",1},
        {"vccorlib110","?CreateValue@Details@Platform@@YGP$AAVObject@2@P$AAVType@2@PBX@Z",2},
        {"vccorlib110","?GetIBoxVtable@Details@Platform@@YGPAXPAX@Z",1},
        {"vccorlib110","?GetIBoxArrayVtable@Details@Platform@@YGPAXPAX@Z",1},
        {"vccorlib110","?GetCmdArguments@Details@Platform@@YAPAPA_WPAH@Z",1},
        // Run 429: CARL catalog enumeration (wintrust), absent from gen table.
        {"wintrust","CryptCATAdminEnumCatalogFromHash",5},
        {"wintrust","CryptCATCatalogInfoFromContext",3},
        // Run 422: the same launch's os-fallback names (fopen_s=3 already
        // answers above). Without these the trap lane guesses 4 words and
        // pops the wrong stack.
        {"msvcrt","_aligned_realloc",3},
        {"msvcrt","_fstati64",2},
        {"shlwapi","SHDeleteEmptyKeyW",2},
        {"ole32","OleRun",1},
        // Run 377: Win32 atom table + LocalSize (Portal/Syberia/TLOU).
        {"kernel32","AddAtomA",1},{"kernel32","AddAtomW",1},
        {"kernel32","FindAtomA",1},{"kernel32","FindAtomW",1},
        {"kernel32","DeleteAtom",1},
        {"kernel32","GetAtomNameA",3},{"kernel32","GetAtomNameW",3},
        {"kernel32","GlobalAddAtomA",1},{"kernel32","GlobalAddAtomW",1},
        {"kernel32","GlobalFindAtomA",1},{"kernel32","GlobalFindAtomW",1},
        {"kernel32","GlobalDeleteAtom",1},
        {"kernel32","GlobalGetAtomNameA",3},{"kernel32","GlobalGetAtomNameW",3},
        {"kernel32","InitAtomTable",1},{"kernel32","LocalSize",1},
        {"msvcrt","_XcptFilter",2},{"msvcrt","_open_osfhandle",2},{"msvcrt","_close",1},
        {"msvcrt","qsort",4},{"msvcrt","bsearch",5},{"msvcrt","signal",2},
        {"msvcrt","raise",1},{"msvcrt","_strcmpi",2},
        {"vcruntime140","__std_exception_copy",2},{"vcruntime140","__std_exception_destroy",1},
        {"vcruntime140","__std_type_info_compare",2},{"vcruntime140","__std_type_info_hash",1},
        {"vcruntime140","__current_exception",0},{"vcruntime140","__current_exception_context",0},
        {"vcruntime140","_except_handler4_common",6},{"vcruntime140","__RTDynamicCast",5},
        {"vcruntime140","__RTtypeid",1},{"vcruntime140","__RTCastToVoid",1},
        {"vcruntime140","__std_terminate",0},{"vcruntime140","__CxxFrameHandler3",4},
        {"vcruntime140","_CxxThrowException",2},{"vcruntime140","_purecall",0},
        {"vcruntime140","_CxxThrowException",2},{"vcruntime140","_purecall",0},
        // run62 (Borderlands 2): msvcr100 carries the same _CxxThrowException
        // the vcruntime140 table above does - 2 args, __stdcall.
        {"msvcr100","_CxxThrowException",2},
        {"vcruntime140","__vcrt_InitializeCriticalSectionEx",3},
        {"msvcp140","_Mtx_init_in_situ",2},{"msvcp140","_Mtx_destroy_in_situ",1},
        {"msvcp140","_Mtx_init",2},{"msvcp140","_Mtx_destroy",1},
        {"msvcp140","_Mtx_lock",1},{"msvcp140","_Mtx_unlock",1},
        {"msvcp140","_Mtx_trylock",1},{"msvcp140","_Mtx_timedlock",2},
        {"msvcp140","_Mtx_clear_owner",1},{"msvcp140","_Mtx_reset_owner",1},
        {"msvcp140","_Mtx_current_owns",1},
        {"msvcp140","_Cnd_init_in_situ",1},{"msvcp140","_Cnd_destroy_in_situ",1},
        {"msvcp140","_Cnd_wait",2},{"msvcp140","_Cnd_timedwait",3},
        {"msvcp140","_Cnd_signal",1},{"msvcp140","_Cnd_broadcast",1},
        {"msvcp140","_Thrd_yield",0},{"msvcp140","_Thrd_sleep",1},
        {"msvcp140","_Thrd_id",0},{"msvcp140","_Thrd_hardware_concurrency",0},
        {"msvcp140","_Xtime_get_ticks",0},
        {"msvcp140","__tiramisu_setprecision_apply",3},
        {"msvcp140","??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z",2},
        {"msvcp140","??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@std@@@Z",2},
        {"msvcp140","??0?$basic_iostream@_WU?$char_traits@_W@std@@@std@@QAE@PAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@@Z",2},
        {"msvcp140","??0?$basic_iostream@_WU?$char_traits@_W@std@@@std@@QAE@PAV?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@@Z",2},
        {"msvcp140","??0?$basic_istream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z",3},
        {"msvcp140","??0?$basic_istream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N1@Z",4},
        {"msvcp140","??0?$basic_istream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@std@@@Z",2},
        {"msvcp140","??0?$basic_istream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z",2},
        {"msvcp140","??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z",3},
        {"msvcp140","??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@std@@@Z",2},
        {"msvcp140","??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z",2},
        {"msvcp140","??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@P6AAAVios_base@1@AAV21@@Z@Z",1},
        {"msvcp140","?seekoff@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE?AV?$fpos@U_Mbstatet@@@2@_JHH@Z",5},
        {"msvcp140","?seekpos@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE?AV?$fpos@U_Mbstatet@@@2@V32@H@Z",8},
        {"msvcp140","??_E?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAEPAXI@Z",1},
        {"msvcp140","??_E?$basic_ios@DU?$char_traits@D@std@@@std@@UAEPAXI@Z",1},
        {"msvcp140","??_E?$basic_istream@DU?$char_traits@D@std@@@std@@UAEPAXI@Z",1},
        {"msvcp140","??_E?$basic_ostream@DU?$char_traits@D@std@@@std@@UAEPAXI@Z",1},
        {"msvcp140","??_E?$basic_iostream@DU?$char_traits@D@std@@@std@@UAEPAXI@Z",1},
        {"msvcp140","?overflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHH@Z",1},
        {"msvcp140","?showmanyc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE_JXZ",0},
        {"msvcp140","?underflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHXZ",0},
        // kernel32 / kernelbase handle-taking & AppPolicy exports
        {"kernel32","SetDllDirectoryA",1},{"kernel32","SetDllDirectoryW",1},
        {"kernel32","CreateThreadpoolIo",4},{"kernel32","StartThreadpoolIo",1},
        {"kernel32","CancelThreadpoolIo",1},{"kernel32","CloseThreadpoolIo",1},
        {"kernel32","WaitForThreadpoolIoCallbacks",2},{"kernel32","BindIoCompletionCallback",3},
        {"kernel32","QueryThreadpoolStackInformation",2},{"kernel32","SetThreadpoolStackInformation",2},
        {"kernel32","AppPolicyGetThreadInitializationType",2},
        {"kernel32","AppPolicyGetCreateFileAccess",2},
        {"kernel32","AppPolicyGetShowDeveloperDiagnostic",2},
        {"kernel32","AppPolicyGetWindowingModel",2},
        {"kernel32","AppPolicyGetClrCompat",2},
        {"kernel32","CreateFile2",5},{"kernel32","ReOpenFile",4},
        {"kernel32","CreateWaitableTimerW",3},{"kernel32","OpenWaitableTimerW",3},
        {"kernel32","OpenWaitableTimerA",3},{"kernel32","GetVolumeInformationByHandleW",8},
        {"kernel32","GetFinalPathNameByHandleA",4},{"kernel32","GetThreadErrorMode",0},
        {"kernel32","GetProcessHeaps",2},{"kernel32","GetThreadIdealProcessorEx",2},
        {"kernel32","QueryInformationJobObject",5},{"kernel32","EmptyWorkingSet",1},
        {"kernel32","K32EmptyWorkingSet",1},{"kernel32","WriteProcessMemory",5},
        {"kernel32","GetNamedPipeClientProcessId",2},{"kernel32","GetNamedPipeServerProcessId",2},
        {"kernel32","WaitNamedPipeA",2},{"kernel32","CreateNamedPipeA",8},
        {"kernel32","CreateMailslotW",4},{"kernel32","CreateMailslotA",4},
        {"kernel32","GetMailslotInfo",5},
        {"kernel32","FindFirstChangeNotificationW",3},{"kernel32","FindFirstChangeNotificationA",3},
        {"kernel32","FindNextChangeNotification",1},{"kernel32","FindCloseChangeNotification",1},
        {"kernel32","GetFileBandwidthReservation",6},{"kernel32","SetFileBandwidthReservation",6},
        {"kernel32","GetFileIoPriorityHintInformation",4},{"kernel32","SetFileIoPriorityHintInformation",4},
        {"kernel32","GetCommState",2},{"kernel32","SetCommState",2},{"kernel32","SetupComm",3},
        {"kernel32","GetCommTimeouts",2},{"kernel32","SetCommTimeouts",2},{"kernel32","ClearCommError",3},
        // GDI+, D3DX9 extras, UxTheme, User32, ComCtl32, Advapi32, Shlwapi, WinSpool, WinMM, DSound, Imm32, MFPlay, TBS, Bthprops
        {"gdiplus","GdipCreateBitmapFromStream",2},{"gdiplus","GdipCreateBitmapFromFile",2},
        {"gdiplus","GdipCreateBitmapFromHBITMAP",3},{"gdiplus","GdipCreateHICONFromBitmap",2},
        {"gdiplus","GdipGetImagePaletteSize",2},{"gdiplus","GdipGetImagePalette",3},
        {"gdiplus","GdipGetImagePixelFormat",2},{"gdiplus","GdipGetImageGraphicsContext",2},
        {"d3dx9_43","D3DXVec3TransformCoord",3},{"d3dx9_43","D3DXVec4Normalize",2},
        {"d3dx9_43","D3DXGetShaderVersion",1},{"d3dx9_43","D3DXCompileShader",10},
        {"d3dx9_43","D3DXCreateMatrixStack",2},{"d3dx9_43","D3DXPlaneTransform",3},
        {"d3dx9_43","D3DXPlaneNormalize",2},{"d3dx9_43","D3DXMatrixOrthoOffCenterRH",7},
        {"d3dx9_43","D3DXMatrixPerspectiveOffCenterRH",7},{"d3dx9_43","D3DXMatrixPerspectiveRH",5},
        {"d3dx9_43","D3DXCreateTextureFromFileExA",14},{"d3dx9_43","D3DXSaveTextureToFileInMemory",5},
        {"d3dx9_43","D3DXSaveTextureToFileW",5},{"d3dx9_43","D3DXCreateEffect",9},
        {"uxtheme","DrawThemeTextEx",9},{"uxtheme","GetThemeSysFont",3},
        {"uxtheme","SetWindowThemeAttribute",4},{"uxtheme","GetThemeBackgroundRegion",6},
        {"uxtheme","GetThemeEnumValue",5},{"uxtheme","GetThemePropertyOrigin",5},
        {"uxtheme","GetThemeTransitionDuration",6},{"uxtheme","GetWindowTheme",1},
        {"uxtheme","DrawThemeParentBackground",3},{"uxtheme","GetThemeBackgroundContentRect",6},
        {"uxtheme","DrawThemeBackgroundEx",6},{"uxtheme","#47",6},
        {"user32","ChangeWindowMessageFilter",2},{"user32","GetPointerFrameTouchInfoHistory",4},
        {"user32","SkipPointerFrameMessages",1},{"user32","UpdateLayeredWindowIndirect",2},
        {"user32","IsWindowArranged",1},{"user32","LoadCursorFromFileA",1},
        {"user32","DdeInitializeW",4},{"user32","DdeInitializeA",4},
        {"user32","DdeUninitialize",1},{"user32","DdeNameService",4},
        {"user32","DdeConnect",4},{"user32","DdeDisconnect",1},
        {"user32","DdeGetData",4},{"user32","DdeFreeDataHandle",1},
        {"user32","DdePostAdvise",3},{"user32","DdeCreateDataHandle",7},
        {"user32","DdeCreateStringHandleW",3},{"user32","DdeCreateStringHandleA",3},
        {"user32","DdeQueryStringW",5},{"user32","DdeQueryStringA",5},
        {"user32","DdeFreeStringHandle",2},{"user32","DdeGetLastError",1},
        {"comctl32","TaskDialog",8},{"comctl32","#344",8},
        {"comctl32","TaskDialogIndirect",4},{"comctl32","#345",4},
        {"advapi32","AddConditionalAce",8},
        {"tbs","Tbsip_Submit_Command",7},
        {"bthprops","BluetoothFindFirstRadio",2},{"bthprops","BluetoothFindRadioClose",1},
        {"bthprops","BluetoothGetRadioInfo",2},{"bthprops","BluetoothFindFirstDevice",2},
        {"bthprops","BluetoothFindNextDevice",2},{"bthprops","BluetoothFindDeviceClose",1},
        {"bthprops","BluetoothEnableDiscovery",2},{"bthprops","BluetoothEnableIncomingConnections",2},
        {"bthprops","BluetoothIsConnectable",1},{"bthprops","BluetoothSdpGetAttributeValue",4},
        {"bthprops","BluetoothSdpGetContainerElementData",4},
        {"bluetoothapis","BluetoothGATTGetServices",5},
        {"bluetoothapis","BluetoothGATTGetCharacteristics",6},
        {"bluetoothapis","BluetoothGATTGetDescriptors",6},
        {"bluetoothapis","BluetoothGATTGetCharacteristicValue",6},
        {"bluetoothapis","BluetoothGATTSetCharacteristicValue",4},
        {"bluetoothapis","BluetoothGATTSetDescriptorValue",5},
        {"bluetoothapis","BluetoothGATTRegisterEvent",6},
        {"bluetoothapis","BluetoothGATTUnregisterEvent",2},
        {"ndfapi","NdfCloseIncident",1},{"ndfapi","NdfCreateWebIncident",2},
        {"ndfapi","NdfExecuteDiagnosis",2},
        {"wintab32","WTInfoA",3},{"wintab32","WTInfoW",3},
        {"wintab32","WTOpenA",3},{"wintab32","WTOpenW",3},
        {"wintab32","WTClose",1},{"wintab32","WTPacketsGet",3},
        {"wintab32","WTPacket",3},{"wintab32","WTEnable",2},
        {"wintab32","WTOverlap",2},{"wintab32","WTGetA",2},
        {"wintab32","WTGetW",2},{"wintab32","WTPacketsPeek",3},
        {"wintab32","WTDataGet",6},{"wintab32","WTDataPeek",6},
        {"wintab32","WTQueueSizeGet",1},{"wintab32","WTQueueSizeSet",2},
        {"wintab32","WTMgrOpen",2},{"wintab32","WTMgrClose",1},
        {"shlwapi","StrFormatKBSizeA",4},{"shlwapi","StrFormatKBSizeW",4},
        {"winspool","GetJobA",6},{"winspool","GetJobW",6},
        {"winmm","mciSendStringA",4},{"winmm","PlaySoundA",3},
        {"mss32","AIL_mem_alloc_lock",1},{"mss32","AIL_sample_buffer_ready",1},
        {"dsound","#1",3},{"dsound","#2",2},{"dsound","#3",2},
        {"dsound","#6",3},{"dsound","#7",2},{"dsound","#8",2},
        {"dsound","#9",2},{"dsound","#10",10},{"dsound","#11",3},{"dsound","#12",3},
        {"dsound","DirectSoundFullDuplexCreate",10},{"dsound","GetDeviceID",2},
        {"xaudio2","CreateAudioReverb",1},{"xaudio2","CreateAudioVolumeMeter",1},
        {"imm32","ImmIsUIMessageA",4},
        {"mfplay","MFPCreateMediaPlayer",6},
        {"steam_api","SteamInternal_GameServer_Init_V2",8},
        {"steam_api","SteamGameServer_GetIPCCallCount",0},
        {"steam_api64","SteamInternal_GameServer_Init_V2",7},
        {"steam_api64","SteamGameServer_GetIPCCallCount",0},
        {"libcef","cef_string_utf16_clear",1},{"libcef","cef_string_utf16_cmp",2},
        {"libcef","cef_string_utf8_to_utf16",3},{"libcef","cef_string_utf16_to_utf8",3},
        {"libcef","cef_string_utf8_clear",1},{"libcef","cef_string_utf16_set",4},
        {"libcef","cef_string_userfree_utf16_free",1},{"libcef","cef_value_create",0},
        {"libcef","cef_string_list_alloc",0},{"libcef","cef_string_list_free",1},
        {"libcef","cef_string_list_size",1},{"libcef","cef_string_list_value",3},
        {"libcef","cef_string_list_append",2},{"libcef","cef_string_map_alloc",0},
        {"libcef","cef_string_map_free",1},{"libcef","cef_string_map_size",1},
        {"libcef","cef_string_map_key",3},{"libcef","cef_string_map_value",3},
        {"libcef","cef_string_map_append",3},{"libcef","cef_string_multimap_alloc",0},
        {"libcef","cef_string_multimap_free",1},{"libcef","cef_string_multimap_size",1},
        {"libcef","cef_string_multimap_key",3},{"libcef","cef_string_multimap_value",3},
        {"libcef","cef_string_multimap_append",3},{"libcef","cef_dictionary_value_create",0},
        {"libcef","cef_list_value_create",0},{"libcef","cef_process_message_create",1},
        {"libcef","cef_v8context_get_current_context",0},{"libcef","cef_v8value_create_undefined",0},
        {"libcef","cef_v8value_create_bool",1},{"libcef","cef_v8value_create_double",2},
        {"libcef","cef_v8value_create_string",1},{"libcef","cef_v8value_create_object",2},
        {"libcef","cef_v8value_create_array",1},{"libcef","cef_v8value_create_function",2},
        {"libcef","cef_execute_process",3},{"libcef","cef_api_hash",1},
        {"libcef","cef_log",4},
        // run395 telemetry (rFactor / Backyard Baseball 01) + x86 table gaps
        {"advapi32","ImpersonateSelf",1},
        {"kernel32","ConvertDefaultLocale",1},{"kernel32","EnumResourceLanguagesA",5},
        {"kernel32","WinExec",2},{"kernel32","_lopen",2},{"kernel32","_lcreat",2},
        {"kernel32","_lread",3},{"kernel32","_lwrite",3},{"kernel32","_llseek",3},
        {"kernel32","_lclose",1},
        {"winspool","DocumentPropertiesA",6},
        {"user32","CreateCursor",7},{"user32","ToAsciiEx",6},{"user32","CheckRadioButton",4},
        {"gdi32","SetMapperFlags",2},
        {"winmm","auxGetNumDevs",0},{"winmm","auxGetDevCapsA",3},{"winmm","auxGetDevCapsW",3},
        {"winmm","auxOutMessage",4},{"winmm","auxSetVolume",2},{"winmm","auxGetVolume",2},
    };
    const bool is_crt_mod =
        mod_eq(module, "msvcrt") || mod_eq(module, "ucrtbase") ||
        mod_eq(module, "ucrtbased") ||
        (strncasecmp(module, "msvcr", 5) == 0) ||
        (strncasecmp(module, "api-ms-win-crt-", 15) == 0);
    const bool is_vcrt_mod = strncasecmp(module, "vcruntime140", 12) == 0;
    const bool is_msvcp_mod = strncasecmp(module, "msvcp", 5) == 0;
    const bool is_bth_mod = mod_eq(module, "bthprops") ||
                            strcasecmp(module, "bthprops.cpl") == 0;
    const bool is_wsp_mod = mod_eq(module, "winspool") ||
                            strcasecmp(module, "winspool.drv") == 0;
    const bool is_xa_mod = strncasecmp(module, "xaudio2", 7) == 0 ||
                           strncasecmp(module, "xapofx", 6) == 0;
    const bool is_winmm_mod = mod_eq(module, "winmm") || mod_eq(module, "winmmbase");
    const bool is_mss_mod = mod_eq(module, "mss32") || mod_eq(module, "mss64") ||
                            mod_eq(module, "miles");
    if (mod_eq(module, "mss64")) {
        if (sym_eq(symbol, "AIL_init_sample")) return 3;
        if (sym_eq(symbol, "AIL_sample_buffer_info")) return 5;
        if (sym_eq(symbol, "AIL_set_sample_channel_levels")) return 3;
    }
    const bool is_appmod =
        strncasecmp(module, "api-ms-win-appmodel-runtime-", 28) == 0;
    const bool is_kbase = mod_eq(module, "kernelbase") ||
                          mod_eq(module, "kernel32legacy") || is_appmod;

    for (size_t i = 0; i < sizeof(k_extra_args) / sizeof(k_extra_args[0]); ++i) {
        if (!sym_eq(symbol, k_extra_args[i].sym)) continue;
        const char* tm = k_extra_args[i].mod;
        if (mod_eq(module, tm) ||
            (is_kbase && strcmp(tm, "kernel32") == 0) ||
            (is_crt_mod && strcmp(tm, "msvcrt") == 0) ||
            (is_vcrt_mod && strcmp(tm, "vcruntime140") == 0) ||
            (is_msvcp_mod && strcmp(tm, "msvcp140") == 0) ||
            (is_bth_mod && strcmp(tm, "bthprops") == 0) ||
            (is_wsp_mod && strcmp(tm, "winspool") == 0) ||
            (is_xa_mod && strcmp(tm, "xaudio2") == 0) ||
            (is_winmm_mod && strcmp(tm, "winmm") == 0) ||
            (is_mss_mod && strcmp(tm, "mss32") == 0)) {
            return k_extra_args[i].n;
        }
    }

    // DirectPlay honest-fail exports (bridge_directplay): stdcall pops.
    ARGENTRY("dplayx", "DirectPlayCreate", 3)
    ARGENTRY("dplayx", "DirectPlayEnumerateA", 2)
    ARGENTRY("dplayx", "DirectPlayEnumerateW", 2)
    ARGENTRY("dplayx", "DirectPlayLobbyCreateA", 5)
    ARGENTRY("dplayx", "DirectPlayLobbyCreateW", 5)
    ARGENTRY("dpnet", "DirectPlay8PeerCreate", 3)
    ARGENTRY("dpnet", "DirectPlay8ClientCreate", 3)
    ARGENTRY("dpnet", "DirectPlay8ServerCreate", 3)
    ARGENTRY("dpnet", "DirectPlay8AddressCreate", 3)
    ARGENTRY("dpnet", "DirectPlay8LobbiedApplicationCreate", 3)
    ARGENTRY("dpnhpast", "DirectPlay8NATResolverCreate", 3)
    ARGENTRY("dpvoice", "DirectPlayVoiceCreate", 3)

    // MSXML COM server exports (bridge_msxml): stdcall pops.
    ARGENTRY("msxml3", "DllGetClassObject", 3)
    ARGENTRY("msxml3", "DllCanUnloadNow", 0)
    ARGENTRY("msxml3", "DllRegisterServer", 0)
    ARGENTRY("msxml3", "DllUnregisterServer", 0)
    ARGENTRY("msxml6", "DllGetClassObject", 3)
    ARGENTRY("msxml6", "DllCanUnloadNow", 0)
    ARGENTRY("msxml6", "DllRegisterServer", 0)
    ARGENTRY("msxml6", "DllUnregisterServer", 0)
    ARGENTRY("msxml", "DllGetClassObject", 3)
    ARGENTRY("msxml", "DllCanUnloadNow", 0)
    ARGENTRY("msxml", "DllRegisterServer", 0)
    ARGENTRY("msxml", "DllUnregisterServer", 0)
    // DirectMusic family COM server exports (bridge_dmusic, R6):
    // stdcall pops. Hand entries until gen_abi regen (SPEC_FOR_MODULE
    // dmusic family added there).
    ARGENTRY("dmusic", "DllGetClassObject", 3)
    ARGENTRY("dmusic", "DllCanUnloadNow", 0)
    ARGENTRY("dmusic", "DllRegisterServer", 0)
    ARGENTRY("dmusic", "DllUnregisterServer", 0)
    ARGENTRY("dmusic", "DllInstall", 2)
    ARGENTRY("dmsynth", "DllGetClassObject", 3)
    ARGENTRY("dmsynth", "DllCanUnloadNow", 0)
    ARGENTRY("dmsynth", "DllRegisterServer", 0)
    ARGENTRY("dmsynth", "DllUnregisterServer", 0)
    ARGENTRY("dmsynth", "DllInstall", 2)
    ARGENTRY("dmloader", "DllGetClassObject", 3)
    ARGENTRY("dmloader", "DllCanUnloadNow", 0)
    ARGENTRY("dmloader", "DllRegisterServer", 0)
    ARGENTRY("dmloader", "DllUnregisterServer", 0)
    ARGENTRY("dmloader", "DllInstall", 2)
    ARGENTRY("dmime", "DllGetClassObject", 3)
    ARGENTRY("dmime", "DllCanUnloadNow", 0)
    ARGENTRY("dmime", "DllRegisterServer", 0)
    ARGENTRY("dmime", "DllUnregisterServer", 0)
    ARGENTRY("dmime", "DllInstall", 2)
    ARGENTRY("dmstyle", "DllGetClassObject", 3)
    ARGENTRY("dmstyle", "DllCanUnloadNow", 0)
    ARGENTRY("dmstyle", "DllRegisterServer", 0)
    ARGENTRY("dmstyle", "DllUnregisterServer", 0)
    ARGENTRY("dmstyle", "DllInstall", 2)
    ARGENTRY("dmband", "DllGetClassObject", 3)
    ARGENTRY("dmband", "DllCanUnloadNow", 0)
    ARGENTRY("dmband", "DllRegisterServer", 0)
    ARGENTRY("dmband", "DllUnregisterServer", 0)
    ARGENTRY("dmband", "DllInstall", 2)
    ARGENTRY("dmcompos", "DllGetClassObject", 3)
    ARGENTRY("dmcompos", "DllCanUnloadNow", 0)
    ARGENTRY("dmcompos", "DllRegisterServer", 0)
    ARGENTRY("dmcompos", "DllUnregisterServer", 0)
    ARGENTRY("dmcompos", "DllInstall", 2)
    ARGENTRY("dmusic32", "DllGetClassObject", 3)
    ARGENTRY("dmusic32", "DllCanUnloadNow", 0)
    ARGENTRY("dmusic32", "DllRegisterServer", 0)
    ARGENTRY("dmusic32", "DllUnregisterServer", 0)
    ARGENTRY("dmusic32", "DllInstall", 2)
    ARGENTRY("dmscript", "DllGetClassObject", 3)
    ARGENTRY("dmscript", "DllCanUnloadNow", 0)
    ARGENTRY("dmscript", "DllRegisterServer", 0)
    ARGENTRY("dmscript", "DllUnregisterServer", 0)
    ARGENTRY("dmscript", "DllInstall", 2)
    ARGENTRY("dmusic", "DirectMusicCreate", 3)
    // R11 net services (bridge_net_services): stdcall pops, in
    // guest slots (httpapi u64 *_ID params are two slots; the
    // wide mask in lookup_wide_mask rejoins them). Hand entries
    // until gen_abi regen (SPEC_FOR_MODULE sensapi/rasapi32/
    // httpapi/websocket added there).
    ARGENTRY("sensapi", "IsNetworkAlive", 1)
    ARGENTRY("sensapi", "IsDestinationReachableA", 2)
    ARGENTRY("sensapi", "IsDestinationReachableW", 2)
    ARGENTRY("rasapi32", "RasDialA", 6)
    ARGENTRY("rasapi32", "RasDialW", 6)
    ARGENTRY("rasapi32", "RasEnumConnectionsA", 3)
    ARGENTRY("rasapi32", "RasEnumConnectionsW", 3)
    ARGENTRY("rasapi32", "RasEnumEntriesA", 5)
    ARGENTRY("rasapi32", "RasEnumEntriesW", 5)
    ARGENTRY("rasapi32", "RasEnumDevicesA", 3)
    ARGENTRY("rasapi32", "RasEnumDevicesW", 3)
    ARGENTRY("rasapi32", "RasGetConnectStatusA", 2)
    ARGENTRY("rasapi32", "RasGetConnectStatusW", 2)
    ARGENTRY("rasapi32", "RasHangUpA", 1)
    ARGENTRY("rasapi32", "RasHangUpW", 1)
    ARGENTRY("rasapi32", "RasGetProjectionInfoA", 4)
    ARGENTRY("rasapi32", "RasGetProjectionInfoW", 4)
    ARGENTRY("rasapi32", "RasGetEntryPropertiesA", 6)
    ARGENTRY("rasapi32", "RasGetEntryPropertiesW", 6)
    ARGENTRY("rasapi32", "RasValidateEntryNameA", 2)
    ARGENTRY("rasapi32", "RasValidateEntryNameW", 2)
    ARGENTRY("rasapi32", "RasGetCountryInfoA", 2)
    ARGENTRY("rasapi32", "RasGetCountryInfoW", 2)
    ARGENTRY("rasapi32", "RasGetErrorStringA", 3)
    ARGENTRY("rasapi32", "RasGetErrorStringW", 3)
    ARGENTRY("httpapi", "HttpInitialize", 3)
    ARGENTRY("httpapi", "HttpTerminate", 2)
    ARGENTRY("httpapi", "HttpCreateHttpHandle", 2)
    ARGENTRY("httpapi", "HttpCreateRequestQueue", 5)
    ARGENTRY("httpapi", "HttpCloseRequestQueue", 1)
    ARGENTRY("httpapi", "HttpCreateServerSession", 3)
    ARGENTRY("httpapi", "HttpCloseServerSession", 2)
    ARGENTRY("httpapi", "HttpCreateUrlGroup", 4)
    ARGENTRY("httpapi", "HttpCloseUrlGroup", 2)
    ARGENTRY("httpapi", "HttpAddUrlToUrlGroup", 6)
    ARGENTRY("httpapi", "HttpRemoveUrlFromUrlGroup", 4)
    ARGENTRY("httpapi", "HttpReceiveHttpRequest", 8)
    ARGENTRY("httpapi", "HttpSendHttpResponse", 11)
    ARGENTRY("httpapi", "HttpCancelHttpRequest", 4)
    ARGENTRY("httpapi", "HttpWaitForDisconnect", 4)
    ARGENTRY("httpapi", "HttpSetUrlGroupProperty", 5)
    ARGENTRY("httpapi", "HttpQueryUrlGroupProperty", 6)
    ARGENTRY("httpapi", "HttpSetServerSessionProperty", 5)
    ARGENTRY("httpapi", "HttpQueryServerSessionProperty", 6)
    ARGENTRY("httpapi", "HttpSetRequestQueueProperty", 4)
    ARGENTRY("httpapi", "HttpQueryRequestQueueProperty", 5)
    ARGENTRY("httpapi", "HttpShutdownRequestQueue", 1)
    ARGENTRY("httpapi", "HttpAddUrl", 3)
    ARGENTRY("httpapi", "HttpRemoveUrl", 2)
    ARGENTRY("httpapi", "HttpReceiveRequestEntityBody", 8)
    ARGENTRY("httpapi", "HttpSendResponseEntityBody", 9)
    ARGENTRY("websocket", "WebSocketCreateClientHandle", 3)
    ARGENTRY("websocket", "WebSocketCreateServerHandle", 3)
    ARGENTRY("websocket", "WebSocketBeginClientHandshake", 7)
    ARGENTRY("websocket", "WebSocketEndClientHandshake", 8)
    ARGENTRY("websocket", "WebSocketBeginServerHandshake", 7)
    ARGENTRY("websocket", "WebSocketEndServerHandshake", 1)
    ARGENTRY("websocket", "WebSocketSend", 4)
    ARGENTRY("websocket", "WebSocketReceive", 4)
    ARGENTRY("websocket", "WebSocketGetAction", 7)
    ARGENTRY("websocket", "WebSocketCompleteAction", 3)
    ARGENTRY("websocket", "WebSocketAbortHandle", 1)
    ARGENTRY("websocket", "WebSocketDeleteHandle", 1)
    ARGENTRY("websocket", "WebSocketGetGlobalProperty", 3)
    // urlmon R7 slice 1 (bridge_urlmon): stdcall pops. Hand entries until
    // the next gen_abi regen picks up the urlmon Wine spec (SPEC_FOR_MODULE
    // now maps it); the hand table wins where both exist.
    ARGENTRY("urlmon", "URLDownloadToFileA", 5)
    ARGENTRY("urlmon", "URLDownloadToFileW", 5)
    ARGENTRY("urlmon", "URLDownloadToCacheFileA", 6)
    ARGENTRY("urlmon", "URLDownloadToCacheFileW", 6)
    ARGENTRY("urlmon", "URLOpenBlockingStreamA", 5)
    ARGENTRY("urlmon", "URLOpenBlockingStreamW", 5)
    ARGENTRY("urlmon", "URLOpenStreamA", 5)
    ARGENTRY("urlmon", "URLOpenStreamW", 5)
    ARGENTRY("urlmon", "FindMimeFromData", 8)
    ARGENTRY("urlmon", "CoInternetGetSession", 3)
    ARGENTRY("urlmon", "CoInternetCreateSecurityManager", 3)
    ARGENTRY("urlmon", "CoInternetCreateZoneManager", 3)
    ARGENTRY("urlmon", "CoInternetParseUrl", 6)
    ARGENTRY("urlmon", "CoInternetCombineUrl", 6)
    ARGENTRY("urlmon", "CoInternetCompareUrl", 3)
    ARGENTRY("urlmon", "CoInternetQueryInfo", 7)
    ARGENTRY("urlmon", "IsValidURL", 3)
    ARGENTRY("urlmon", "ObtainUserAgentString", 3)
    ARGENTRY("urlmon", "URLOpenPullStreamA", 5)
    ARGENTRY("urlmon", "URLOpenPullStreamW", 5)
    ARGENTRY("urlmon", "CreateURLMoniker", 3)
    ARGENTRY("urlmon", "CreateURLMonikerEx", 4)
    ARGENTRY("urlmon", "RegisterBindStatusCallback", 4)
    ARGENTRY("urlmon", "RevokeBindStatusCallback", 2)

    // R10 setupapi/cfgmgr32 slice 1 (bridge_hid): stdcall pops. Hand
    // entries until the next gen_abi regen; hand table wins where both exist.
    ARGENTRY("setupapi", "SetupDiGetDevicePropertyW", 8)
    ARGENTRY("setupapi", "SetupDiGetDevicePropertyA", 8)
    ARGENTRY("setupapi", "SetupOpenInfFileW", 4)
    ARGENTRY("setupapi", "SetupOpenInfFileA", 4)
    ARGENTRY("setupapi", "SetupCloseInfFile", 1)
    ARGENTRY("setupapi", "SetupFindFirstLineW", 4)
    ARGENTRY("setupapi", "SetupFindFirstLineA", 4)
    ARGENTRY("setupapi", "SetupFindNextLine", 2)
    ARGENTRY("setupapi", "SetupFindNextMatchLineW", 3)
    ARGENTRY("setupapi", "SetupFindNextMatchLineA", 3)
    ARGENTRY("setupapi", "SetupGetLineCountW", 2)
    ARGENTRY("setupapi", "SetupGetLineCountA", 2)
    ARGENTRY("setupapi", "SetupGetFieldCount", 1)
    ARGENTRY("setupapi", "SetupGetStringFieldW", 5)
    ARGENTRY("setupapi", "SetupGetStringFieldA", 5)
    ARGENTRY("setupapi", "SetupGetIntField", 3)
    ARGENTRY("setupapi", "SetupGetLineTextW", 7)
    ARGENTRY("setupapi", "SetupGetLineTextA", 7)
    ARGENTRY("setupapi", "CM_Get_Device_Interface_List_SizeA", 4)
    ARGENTRY("setupapi", "CM_Get_Device_Interface_ListA", 5)
    ARGENTRY("setupapi", "CM_Get_DevNode_Status", 4)
    ARGENTRY("setupapi", "CM_Get_Child", 3)
    ARGENTRY("setupapi", "CM_Get_Sibling", 3)
    ARGENTRY("setupapi", "CM_Get_Device_ID_Size", 3)
    ARGENTRY("setupapi", "CM_Get_Device_Interface_PropertyW", 6)
    ARGENTRY("setupapi", "CM_Get_Device_Interface_PropertyA", 6)
    ARGENTRY("setupapi", "CM_Register_Notification", 4)
    ARGENTRY("setupapi", "CM_Unregister_Notification", 1)
    ARGENTRY("cfgmgr32", "CM_Get_Device_Interface_List_SizeA", 4)
    ARGENTRY("cfgmgr32", "CM_Get_Device_Interface_ListA", 5)
    ARGENTRY("cfgmgr32", "CM_Get_DevNode_Status", 4)
    ARGENTRY("cfgmgr32", "CM_Get_Child", 3)
    ARGENTRY("cfgmgr32", "CM_Get_Sibling", 3)
    ARGENTRY("cfgmgr32", "CM_Get_Device_ID_Size", 3)
    ARGENTRY("cfgmgr32", "CM_Get_Device_Interface_PropertyW", 6)
    ARGENTRY("cfgmgr32", "CM_Get_Device_Interface_PropertyA", 6)
    ARGENTRY("cfgmgr32", "CM_Register_Notification", 4)
    ARGENTRY("cfgmgr32", "CM_Unregister_Notification", 1)

    if (symbol && symbol[0] == '?') {
        int mn = 0;
        if (decode_msvc_mangled_abi(symbol, nullptr, &mn)) return mn;
    }

    // Stdcall @N-decorated exports (e.g. mss32.dll _AIL_init_sample@12).
    if (symbol) {
        const char* at = strrchr(symbol, '@');
        if (at && at > symbol && at[1] >= '0' && at[1] <= '9') {
            char* endp = nullptr;
            unsigned long bytes = strtoul(at + 1, &endp, 10);
            if (endp && *endp == '\0' && (bytes % 4u) == 0) {
                return (int)(bytes / 4u);
            }
        }
    }

    // Generated table (Wine specs + bridge prototypes) answers every export
    // the hand table above does not name. The hand table wins where it has an
    // entry so a deliberate correction there is authoritative. The alias
    // rewrites above may have folded the module onto a sibling (mfplat -> mf,
    // winmmbase -> winmm), so try the import's own name too.
    // D3DX8 Assemble* is 6-arg (src,len,flags,constants,shader,errors),
    // not D3DX9's 7-arg defines/include form the alias above would give.
    if (module_in && (mod_eq(module_in, "d3dx8_92") ||
                      mod_eq(module_in, "d3dx8_81")) &&
        symbol && (sym_eq(symbol, "D3DXAssembleShader") ||
                   sym_eq(symbol, "D3DXAssembleVertexShader") ||
                   sym_eq(symbol, "D3DXAssemblePixelShader")))
        return 6;
    int gen = lookup_generated_abi(module, symbol, nullptr);
    if (gen < 0 && module_in != module)
        gen = lookup_generated_abi(module_in, symbol, nullptr);
    if (gen >= 0) return gen;

    // Classic COM is one implementation registered under ole32, combase and
    // the core-com/marshal contracts (com-routing unification, 2026-12-22);
    // arity entries for the classic symbols are keyed ole32, and the apiset
    // rewrite above already folded the contracts onto combase, so a combase
    // import that missed above answers with the ole32 entry.
    if (module && mod_eq(module, "combase"))
        return lookup_arg_count("ole32", symbol);

    // Default: unknown, return -1 to indicate "use default"
    return -1;
    #undef ARGENTRY
}

// Conformance API: the argument count this bridge will pop for module!symbol,
// or -1 when no ABI entry exists. -1 is not harmless - the trap dispatcher then
// falls back to a 4-argument guess, which is exactly how a 1-arg stdcall once
// ate OpenTTD's return address and jumped to 0x0000B5E3. The conformance suite
// requires every registered BUILTIN symbol to answer without guessing.
int trt_abi_arg_count(const char* module, const char* symbol) {
    if (!module || !symbol) return -1;
    int n = lookup_arg_count(module, symbol);
    if (n >= 0) return n;
    // The table stores module names without the extension; retry stripped.
    char bare[96];
    size_t len = strcspn(module, ".");
    if (len == 0 || len >= sizeof(bare)) return -1;
    memcpy(bare, module, len);
    bare[len] = 0;
    if (strcmp(bare, module) == 0) return -1;
    return lookup_arg_count(bare, symbol);
}

// ---- Calling-convention helpers ----
static int ieq_n(const char* a, const char* b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char ca = a[i], cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb) return 0;
        if (!ca) return 1;
    }
    return 1;
}
static int mod_eq(const char* a, const char* b) {
    size_t la = strcspn(a, "."), lb = strcspn(b, ".");
    return la == lb && ieq_n(a, b, la);
}
static int sym_eq(const char* a, const char* b) { return strcmp(a, b) == 0; }
static bool x86_ansi_crt(const char* module) {
    return module && (mod_eq(module, "msvcrt") || mod_eq(module, "ucrtbase") ||
        mod_eq(module, "ucrtbased") || strncasecmp(module, "msvcr", 5) == 0 ||
        strncasecmp(module, "api-ms-win-crt-", 15) == 0);
}

// __cdecl / variadic exports: the CALLER cleans the stack, so the trap
// dispatcher pops only the return address.
static int lookup_cdecl(const char* module, const char* symbol) {
    if (module && mod_eq(module,"vcomp120") && trt_legacy_slots(module,symbol)>=0) return 1;
    if (x86_msvcp_clock(module, symbol)) return 1;
    if (module && mod_eq(module, "msvcr100") && trt_pe32_find_vc10_exception(symbol, true))
        return 0;
    if (x86_msvcp_math_arg_count(module, symbol) >= 0) return 1;
    if (symbol && sym_eq(symbol, "_CxxThrowException")) return 0; // __stdcall
    // R15: CStringT::Format/AppendFormat are __cdecl varargs members on
    // x86 (this on the stack, caller cleans); the mangled decoder does
    // not answer the QAAX...ZZ spelling.
    if (module && symbol && (mod_eq(module, "mfc140") ||
                             mod_eq(module, "mfc140u")) &&
        (strstr(symbol, "?Format@?$CStringT@") == symbol ||
         strstr(symbol, "?AppendFormat@?$CStringT@") == symbol))
        return 1;
    if (symbol && symbol[0] == '?') {
        int mc = 0;
        if (decode_msvc_mangled_abi(symbol, &mc, nullptr)) return mc;
    }
    if (symbol) {
        const char* at = strrchr(symbol, '@');
        if (at && at > symbol && at[1] >= '0' && at[1] <= '9') {
            char* endp = nullptr;
            strtoul(at + 1, &endp, 10);
            if (endp && *endp == '\0') return 0; // _foo@N stdcall
        }
    }
    int gen_cdecl = 0;
    if (lookup_generated_abi(module, symbol, &gen_cdecl) >= 0 && gen_cdecl) return 1;
    if (module_is_cdecl(module)) return 1;
    if (module && strncasecmp(module, "msvcp", 5) == 0 && symbol &&
        (strncmp(symbol, "_Mtx_", 5) == 0 || strncmp(symbol, "_Cnd_", 5) == 0 ||
         strncmp(symbol, "_Thrd_", 6) == 0 || strcmp(symbol, "_Xtime_get_ticks") == 0 ||
         strcmp(symbol, "__tiramisu_setprecision_apply") == 0)) {
        return 1;
    }
    if (mod_eq(module, "msvcrt") && (sym_eq(symbol, "_telli64") ||
        sym_eq(symbol, "_ultoa") || sym_eq(symbol, "strspn"))) return 1;
    static const char* k_cdecl[] = {
        "printf", "fprintf", "sprintf", "snprintf", "_snprintf", "vsprintf",
        "TraceMessage",  // advapi32 WINAPIV: cdecl variadic, caller cleans
        "NdrClientCall", "NdrClientCall2", "NdrClientCall3",
        "NdrClientCall4", "NdrAsyncClientCall",
        "Ndr64AsyncClientCall",  // rpcrt4 MIDL stubs: cdecl variadic
        "MIDL_user_allocate", "MIDL_user_free",  // rpcrt4: cdecl
        "vprintf", "scanf", "fscanf", "sscanf", "malloc", "calloc", "realloc",
        "free", "wsprintfA", "wsprintfW", "wvsprintfA", "wvsprintfW", nullptr};
    for (int i = 0; k_cdecl[i]; i++)
        if (sym_eq(symbol, k_cdecl[i])) return 1;
    return 0;
}

// Which arguments are guest pointers (bit i = arg i). Known APIs get an exact
// mask; unknown ones fall back to a conservative heuristic.
static uint32_t lookup_ptr_mask(x86_context* ctx, const char* module,
                                const char* symbol, const uint32_t* args,
                                int nargs) {
    #define P(m) return (m)
    if ((mod_eq(module, "kernel32") && (sym_eq(symbol, "GetDiskFreeSpaceExW") ||
                                        sym_eq(symbol, "GetDiskFreeSpaceExA"))) ||
        (mod_eq(module, "shell32") && sym_eq(symbol, "SHGetDiskFreeSpaceExW"))) P(0xF);
    if (mod_eq(module, "shell32") && sym_eq(symbol, "SHGetSettings")) P(0x1);
    if (sym_eq(symbol, "CloseHandle") || sym_eq(symbol, "WaitForSingleObject") ||
        sym_eq(symbol, "WaitForSingleObjectEx") || sym_eq(symbol, "GetExitCodeProcess")) {
        if (x86_kernel_module(module)) P(sym_eq(symbol, "GetExitCodeProcess") ? 0x2 : 0x0);
    }
    if (const auto* sync = lookup_sync_name_spec(module, symbol)) P(sync->ptr_mask);
    if (mod_eq(module, "fmod") || mod_eq(module, "fmodl") ||
        mod_eq(module, "fmodex") || mod_eq(module, "fmodex64") ||
        mod_eq(module, "fmodstudio") || mod_eq(module, "fmodstudiol")) {
        // FMOD handles are opaque pointers into the bridge's object table, not
        // guest data; translate only the real out/data arguments. Without the
        // explicit mask the page-mapped heuristic rewrites handle values.
        if (sym_eq(symbol, "FMOD_System_Create")) P(0x1);
        if (sym_eq(symbol, "FMOD_System_Init")) P(0x8);
        if (sym_eq(symbol, "FMOD_System_GetMasterChannelGroup")) P(0x2);
        if (sym_eq(symbol, "FMOD_System_CreateSound") ||
            sym_eq(symbol, "FMOD_System_CreateStream")) P(0x1A);
        if (sym_eq(symbol, "FMOD_System_PlaySound")) P(0x10);
        if (sym_eq(symbol, "FMOD_Sound_GetMode") ||
            sym_eq(symbol, "FMOD_Sound_GetLength") ||
            sym_eq(symbol, "FMOD_Channel_GetVolume") ||
            sym_eq(symbol, "FMOD_Channel_GetPaused") ||
            sym_eq(symbol, "FMOD_Channel_IsPlaying")) P(0x2);
        if (sym_eq(symbol, "FMOD_Memory_Initialize")) P(0x5);
        if (sym_eq(symbol, "FMOD_Debug_Initialize")) P(0x2);
        if (sym_eq(symbol, "FMOD_System_Release") ||
            sym_eq(symbol, "FMOD_System_Close") ||
            sym_eq(symbol, "FMOD_System_Update") ||
            sym_eq(symbol, "FMOD_System_SetOutput") ||
            sym_eq(symbol, "FMOD_System_SetSpeakerMode") ||
            sym_eq(symbol, "FMOD_System_SetDSPBufferSize") ||
            sym_eq(symbol, "FMOD_Sound_Release") ||
            sym_eq(symbol, "FMOD_Sound_SetMode") ||
            sym_eq(symbol, "FMOD_Channel_Stop") ||
            sym_eq(symbol, "FMOD_Channel_SetVolume") ||
            sym_eq(symbol, "FMOD_Channel_SetPaused") ||
            sym_eq(symbol, "FMOD_Channel_SetFrequency") ||
            sym_eq(symbol, "FMOD_Channel_SetPosition") ||
            sym_eq(symbol, "FMOD_ChannelGroup_AddChannelGroup") ||
            sym_eq(symbol, "FMOD_ChannelGroup_SetVolume")) P(0x0);
    }
    // R13 oleaut32 Var<X>From<Y> / VarBstrFrom<Y>: the out-pointer is
    // the last guest slot; a Str/Dec source pointer is slot 0. Without
    // this the page-mapped heuristic can miss an untouched out buffer
    // and the bridge writes through a raw guest VA.
    if (mod_eq(module, "oleaut32") && symbol &&
        strncmp(symbol, "Var", 3) == 0 && nargs > 0) {
        const char* from = strstr(symbol, "From");
        if (from && from != symbol + 3) {
            uint32_t m = 1u << (nargs - 1);
            if (!strcmp(from + 4, "Str") || !strcmp(from + 4, "Dec"))
                m |= 0x1;
            P(m);
        }
    }
    if (mod_eq(module, "kernel32") || mod_eq(module, "kernelbase") ||
        mod_eq(module, "kernel32legacy")) {
        if (sym_eq(symbol, "CreateFileA") || sym_eq(symbol, "CreateFileW")) P(0x9);
        if (sym_eq(symbol, "ReadFile") || sym_eq(symbol, "WriteFile")) P(0x1A);
        if (sym_eq(symbol, "GetModuleHandleA") || sym_eq(symbol, "GetModuleHandleW")) P(0x1);
        if (sym_eq(symbol, "LoadLibraryA") || sym_eq(symbol, "LoadLibraryW")) P(0x1);
        if (sym_eq(symbol, "SetDllDirectoryA") || sym_eq(symbol, "SetDllDirectoryW")) P(0x1);
        if (sym_eq(symbol, "LoadLibraryExA") || sym_eq(symbol, "LoadLibraryExW")) P(0x1);
        if (sym_eq(symbol, "GetModuleFileNameA") || sym_eq(symbol, "GetModuleFileNameW")) P(0x2);
        if (sym_eq(symbol, "GetEnvironmentVariableA") || sym_eq(symbol, "GetEnvironmentVariableW")) P(0x3);
        if (sym_eq(symbol, "SetEnvironmentVariableA") || sym_eq(symbol, "SetEnvironmentVariableW")) P(0x3);
        if (sym_eq(symbol, "MultiByteToWideChar")) P(0x14);
        // WideCharToMultiByte(cp, flags, src, srclen, dst, dstlen, def,
        // used): def (arg 6) and used (arg 7) are guest pointers too.
        // Sharing MultiByteToWideChar's 0x14 mask passed them as raw
        // 32-bit VAs; codepage.cpp dereferences def[0] and writes *used,
        // host-AVing x86 guests that pass either (Umineko/LISA/Undertale/
        // deltarune-yellow/Batman host_fault tiramisu.exe+0x3b1022).
        if (sym_eq(symbol, "WideCharToMultiByte")) P(0xD4);
        if (sym_eq(symbol, "OutputDebugStringA") || sym_eq(symbol, "OutputDebugStringW")) P(0x1);
        if (sym_eq(symbol, "GetSystemInfo") || sym_eq(symbol, "GetNativeSystemInfo") || sym_eq(symbol, "GetVersionExA") ||
            sym_eq(symbol, "GetVersionExW")) P(0x1);
        if (sym_eq(symbol, "RtlMoveMemory")) P(0x3);
        // Symbols the CRT resolves at runtime (api-set -> kernel32) take guest
        // pointers too; without these the bridge would see a raw guest VA.
        if (sym_eq(symbol, "InitializeCriticalSection") ||
            sym_eq(symbol, "InitializeCriticalSectionEx") ||
            sym_eq(symbol, "InitializeSListHead") ||
            sym_eq(symbol, "RtlCaptureContext") ||
            sym_eq(symbol, "SetThreadStackGuarantee") ||
            sym_eq(symbol, "EncodePointer") || sym_eq(symbol, "DecodePointer")) P(0x1);
        if (sym_eq(symbol, "GetThreadTimes") || sym_eq(symbol, "GetProcessTimes")) P(0x1C);
        // Time APIs take a FILETIME/SYSTEMTIME out-pointer as arg 0 (or
        // args 0-2). Without an explicit entry the mask falls through to the
        // page-mapped heuristic, which misses a buffer the guest allocated
        // but never touched -- and the bridge then receives the raw guest VA
        // and writes the FILETIME through it (Undertale, issue #12).
        if (sym_eq(symbol, "GetSystemTimeAsFileTime") ||
            sym_eq(symbol, "GetSystemTimePreciseAsFileTime") ||
            sym_eq(symbol, "GetSystemTime") || sym_eq(symbol, "GetLocalTime") ||
            sym_eq(symbol, "QueryPerformanceCounter") ||
            sym_eq(symbol, "QueryPerformanceFrequency") ||
            sym_eq(symbol, "GetTimeZoneInformation")) P(0x1);
        if (sym_eq(symbol, "FileTimeToSystemTime") ||
            sym_eq(symbol, "SystemTimeToFileTime") ||
            sym_eq(symbol, "FileTimeToLocalFileTime") ||
            sym_eq(symbol, "CompareFileTime")) P(0x3);
        if (sym_eq(symbol, "GetSystemTimes")) P(0x7);
        if (sym_eq(symbol, "QueryThreadCycleTime")) P(0x2);
        if (sym_eq(symbol, "GetProcessAffinityMask")) P(0x6);
        if (sym_eq(symbol, "GetFileInformationByHandleEx")) P(0x8);
        if (sym_eq(symbol, "RtlZeroMemory")) P(0x1);
        if (sym_eq(symbol, "RtlFillMemory")) P(0x1);
        if (sym_eq(symbol, "lstrlenA") || sym_eq(symbol, "lstrlenW")) P(0x1);
        if (sym_eq(symbol, "lstrcpyA") || sym_eq(symbol, "lstrcpyW") ||
            sym_eq(symbol, "lstrcatA") || sym_eq(symbol, "lstrcatW") ||
            sym_eq(symbol, "lstrcpynA") || sym_eq(symbol, "lstrcpynW") ||
            sym_eq(symbol, "GetLongPathNameA") || sym_eq(symbol, "GetLongPathNameW") ||
            sym_eq(symbol, "GetShortPathNameA") || sym_eq(symbol, "GetShortPathNameW")) P(0x3);
        if (sym_eq(symbol, "GetPrivateProfileStringA") ||
            sym_eq(symbol, "GetPrivateProfileStringW")) P(0x2F);
        if (sym_eq(symbol, "WritePrivateProfileStringA") ||
            sym_eq(symbol, "WritePrivateProfileStringW")) P(0xF);
        if (sym_eq(symbol, "GetPrivateProfileIntA") ||
            sym_eq(symbol, "GetPrivateProfileIntW")) P(0xB);
        if (sym_eq(symbol, "GetPrivateProfileIntA") ||
            sym_eq(symbol, "GetPrivateProfileIntW")) P(0xB);
        // Run 385 kernel32 surface.
        if (sym_eq(symbol, "GetProfileIntW")) P(0x3);
        if (sym_eq(symbol, "DiscardVirtualMemory")) P(0x1);
        if (sym_eq(symbol, "LocalLock") || sym_eq(symbol, "LocalUnlock") ||
            sym_eq(symbol, "LocalFlags") || sym_eq(symbol, "LocalHandle"))
            P(0);
        if (sym_eq(symbol, "WaitForMultipleObjects")) P(0x1);
    }
    if (mod_eq(module, "user32")) {
        if (sym_eq(symbol, "MessageBoxA") || sym_eq(symbol, "MessageBoxW")) P(0x6);
        if (sym_eq(symbol, "RegisterClassA") || sym_eq(symbol, "RegisterClassW") ||
            sym_eq(symbol, "RegisterClassExA") || sym_eq(symbol, "RegisterClassExW")) P(0x1);
        if (sym_eq(symbol, "GetMessageA") || sym_eq(symbol, "GetMessageW") ||
            sym_eq(symbol, "PeekMessageA") || sym_eq(symbol, "PeekMessageW")) P(0x2);
        if (sym_eq(symbol, "BeginPaint") || sym_eq(symbol, "EndPaint") ||
            sym_eq(symbol, "GetClientRect") || sym_eq(symbol, "GetWindowRect")) P(0x2);
        if (sym_eq(symbol, "SetWindowTextA") || sym_eq(symbol, "SetWindowTextW") ||
            sym_eq(symbol, "GetWindowTextA") || sym_eq(symbol, "GetWindowTextW")) P(0x2);
        if (sym_eq(symbol, "LoadIconA") || sym_eq(symbol, "LoadIconW") ||
            sym_eq(symbol, "LoadCursorA") || sym_eq(symbol, "LoadCursorW")) P(0x2);
        if (sym_eq(symbol, "DispatchMessageA") || sym_eq(symbol, "DispatchMessageW")) P(0x1);
        if (sym_eq(symbol,"PtInRect") || sym_eq(symbol,"SetRect") || sym_eq(symbol,"SetRectEmpty") ||
            sym_eq(symbol,"OffsetRect") || sym_eq(symbol,"InflateRect") || sym_eq(symbol,"IsRectEmpty")) P(1);
        if (sym_eq(symbol,"IntersectRect") || sym_eq(symbol,"UnionRect") || sym_eq(symbol,"SubtractRect")) P(7);
        if (sym_eq(symbol,"CopyRect") || sym_eq(symbol,"EqualRect")) P(3);
        if (sym_eq(symbol,"WindowFromPoint") || sym_eq(symbol,"ChildWindowFromPoint") ||
            sym_eq(symbol,"ChildWindowFromPointEx") || sym_eq(symbol,"MonitorFromPoint")) P(0);
        if (sym_eq(symbol, "GetDlgItemInt")) P(0x4);
        if (sym_eq(symbol, "CreateAcceleratorTableA") ||
            sym_eq(symbol, "CreateAcceleratorTableW")) P(0x1);
        if (sym_eq(symbol, "LoadAcceleratorsA") ||
            sym_eq(symbol, "LoadAcceleratorsW")) P(0x2);
        if (sym_eq(symbol, "CreateIcon")) P(0x60);
        if (sym_eq(symbol, "CreateIcon")) P(0x60);
        // Run 385: rect/text/data pointer args (handles unmasked).
        if (sym_eq(symbol, "DrawFrameControl")) P(0x2);
        if (sym_eq(symbol, "DrawStateA") || sym_eq(symbol, "DrawStateW") ||
            sym_eq(symbol, "GrayStringA") || sym_eq(symbol, "GrayStringW"))
            P(0x8);
        if (sym_eq(symbol, "DuplicateIcon")) P(0);
        if (sym_eq(symbol, "TranslateAcceleratorA") ||
            sym_eq(symbol, "TranslateAcceleratorW")) P(0x4);
        if (sym_eq(symbol, "wsprintfA") || sym_eq(symbol, "wsprintfW")) P(0x3);
        if (sym_eq(symbol, "wvsprintfA") || sym_eq(symbol, "wvsprintfW")) P(0x7);
        if (sym_eq(symbol, "InvalidateRect")) P(0x2);
        if (sym_eq(symbol, "CreateWindowExA") || sym_eq(symbol, "CreateWindowExW")) P(0x7006);
        if (sym_eq(symbol, "SystemParametersInfoW") || sym_eq(symbol, "SystemParametersInfoA") ||
            sym_eq(symbol, "SystemParametersInfo") || sym_eq(symbol, "SystemParametersInfoForDpi") ||
            sym_eq(symbol, "_SystemParametersInfoW@16") ||
            sym_eq(symbol, "_SystemParametersInfoA@16") ||
            sym_eq(symbol, "_SystemParametersInfo@16") ||
            sym_eq(symbol, "_SystemParametersInfoForDpi@20")) P(0x4);
    }
    if (mod_eq(module, "gdi32")) {
        if (sym_eq(symbol, "TextOutA") || sym_eq(symbol, "TextOutW")) P(0x8);
        if (sym_eq(symbol, "SelectObject")) P(0x0);
        // run113: POINT/SIZE/RECT out-pointers and array arguments.
        if (sym_eq(symbol, "GetViewportOrgEx") ||
            sym_eq(symbol, "GetWindowOrgEx") ||
            sym_eq(symbol, "GetViewportExtEx") ||
            sym_eq(symbol, "GetWindowExtEx") ||
            sym_eq(symbol, "RectVisible")) P(0x2);
        if (sym_eq(symbol, "OffsetViewportOrgEx") ||
            sym_eq(symbol, "OffsetWindowOrgEx") ||
            sym_eq(symbol, "SetViewportExtEx") ||
            sym_eq(symbol, "SetWindowExtEx") ||
            sym_eq(symbol, "DPtoLP") || sym_eq(symbol, "LPtoDP")) P(0x8);
        if (sym_eq(symbol, "ScaleViewportExtEx") ||
            sym_eq(symbol, "ScaleWindowExtEx")) P(0x20);
        if (sym_eq(symbol, "CreateDIBitmap")) P(0x1A);
        if (sym_eq(symbol, "CopyMetaFileA") ||
            sym_eq(symbol, "CopyMetaFileW")) P(0x2);
        if (sym_eq(symbol, "Escape")) P(0x28);
        if (sym_eq(symbol, "GetSystemPaletteEntries")) P(0x8);
    }
    // run113 Portal/Source-tools pointer arguments.
    if (mod_eq(module, "kernel32") || mod_eq(module, "kernelbase")) {
        if (sym_eq(symbol, "CopyFileA")) P(0x3);
        if (sym_eq(symbol, "GetFileAttributesExA")) P(0x5);
        if (sym_eq(symbol, "GetVolumeInformationA")) P(0x7B);
        if (sym_eq(symbol, "GetProfileStringA")) P(0xF);
        if (sym_eq(symbol, "GetProfileIntA")) P(0x3);
        if (sym_eq(symbol, "WriteProfileStringA")) P(0x7);
        if (sym_eq(symbol, "GlobalAddAtomA") ||
            sym_eq(symbol, "GlobalAddAtomW") ||
            sym_eq(symbol, "GlobalFindAtomA") ||
            sym_eq(symbol, "GlobalFindAtomW")) P(0x1);
        if (sym_eq(symbol, "GlobalGetAtomNameA") ||
            sym_eq(symbol, "GlobalGetAtomNameW")) P(0x2);
        // run377 local atom pointer args (Syberia, PE32 lane).
        if (sym_eq(symbol, "AddAtomA") || sym_eq(symbol, "AddAtomW") ||
            sym_eq(symbol, "FindAtomA") || sym_eq(symbol, "FindAtomW"))
            P(0x1);
        if (sym_eq(symbol, "GetAtomNameA") ||
            sym_eq(symbol, "GetAtomNameW")) P(0x2);
        if (sym_eq(symbol, "LoadStringA")) P(0x4);
        // Console screen buffer: buffer/attrs (arg1) + count out (arg4).
        if (sym_eq(symbol, "ReadConsoleOutputCharacterA") ||
            sym_eq(symbol, "ReadConsoleOutputCharacterW") ||
            sym_eq(symbol, "ReadConsoleOutputAttribute") ||
            sym_eq(symbol, "WriteConsoleOutputCharacterA") ||
            sym_eq(symbol, "WriteConsoleOutputCharacterW") ||
            sym_eq(symbol, "WriteConsoleOutputAttribute") ||
            sym_eq(symbol, "WriteConsoleOutputAttributeA")) P(0x12);
        if (sym_eq(symbol, "FillConsoleOutputCharacterA") ||
            sym_eq(symbol, "FillConsoleOutputCharacterW") ||
            sym_eq(symbol, "FillConsoleOutputAttribute")) P(0x10);
        if (sym_eq(symbol, "ApiSetQueryApiSetPresence")) P(0x3);
        if (sym_eq(symbol, "ApiSetQueryApiSetPresenceEx")) P(0x7);
        if (sym_eq(symbol, "Wow64GetThreadContext")) P(0x2);
    }
    if (mod_eq(module, "ntdll")) {
        if (sym_eq(symbol, "ApiSetQueryApiSetPresence")) P(0x3);
        if (sym_eq(symbol, "ApiSetQueryApiSetPresenceEx")) P(0x7);
        // run388 Nt*Key: handle-out / OBJECT_ATTRIBUTES / value-name /
        // info / data / result-length slots are guest pointers.
        if (sym_eq(symbol, "NtCreateKey")) P(0x45);
        if (sym_eq(symbol, "NtOpenKeyEx")) P(0x5);
        if (sym_eq(symbol, "NtDeleteKey")) P(0x0);
        if (sym_eq(symbol, "NtQueryValueKey")) P(0x3A);
        if (sym_eq(symbol, "NtSetValueKey")) P(0x12);
        if (sym_eq(symbol, "RtlFormatCurrentUserKeyPath")) P(0x1);
        if (sym_eq(symbol, "RtlGetLastNtStatus")) P(0x0);
    }
    if (mod_eq(module, "wintrust")) {
        if (sym_eq(symbol, "CryptCATOpen")) P(0x1);
        if (sym_eq(symbol, "CryptCATEnumerateMember")) P(0x0);
        if (sym_eq(symbol, "CryptCATClose")) P(0x0);
        if (sym_eq(symbol, "CryptCATAdminEnumCatalogFromHash")) P(0x12);
        if (sym_eq(symbol, "CryptCATCatalogInfoFromContext")) P(0x2);
    }
    if (mod_eq(module, "userenv")) {
        if (sym_eq(symbol, "DeriveAppContainerSidFromAppContainerName"))
            P(0x7);
    }
    if (mod_eq(module, "mfplat")) {
        if (sym_eq(symbol, "MFInvokeCallback")) P(0x3);
        if (sym_eq(symbol, "MFCreateDXGISurfaceBuffer")) P(0x13);
    }
    if (mod_eq(module, "user32")) {
        if (sym_eq(symbol, "LoadStringA") || sym_eq(symbol, "LoadStringW"))
            P(0x4);
        if (sym_eq(symbol, "CharUpperBuffA")) P(0x1);
        if (sym_eq(symbol, "CopyAcceleratorTableA") ||
            sym_eq(symbol, "CopyAcceleratorTableW")) P(0x2);
        if (sym_eq(symbol, "CreateDialogIndirectParamA") ||
            sym_eq(symbol, "CreateDialogIndirectParamW")) P(0x2);

        if (sym_eq(symbol, "GetProcessDefaultLayout")) P(0x1);
    }
    if (mod_eq(module, "shell32")) {
        if (sym_eq(symbol, "SHBrowseForFolderA") ||
            sym_eq(symbol, "SHBrowseForFolderW")) P(0x1);
        if (sym_eq(symbol, "DragQueryFileA") ||
            sym_eq(symbol, "DragQueryFileW")) P(0x4);
        if (sym_eq(symbol, "SHAppBarMessage")) P(0x2);
        if (sym_eq(symbol, "SHGetPathFromIDListA") ||
            sym_eq(symbol, "SHGetPathFromIDListW")) P(0x3);
        if (sym_eq(symbol, "SHGetSpecialFolderLocation")) P(0x4);
        if (sym_eq(symbol, "PrivateExtractIconsW")) P(0x31);
        if (sym_eq(symbol, "SHGetImageList") ||
            sym_eq(symbol, "#727")) P(0x6);
        if (sym_eq(symbol, "CryptMsgClose")) P(0x1);
        if (sym_eq(symbol, "OleDraw")) P(0xd);
        if (sym_eq(symbol, "SetSystemCursor")) P(0x1);
        if (sym_eq(symbol, "WMCreateReader") ||
            sym_eq(symbol, "WMCreateSyncReader")) P(0x5);
        if (sym_eq(symbol, "WMCreateWriter")) P(0x3);
        if (sym_eq(symbol, "WMCreateProfileManager") ||
            sym_eq(symbol, "WMCreateWriterFileSink")) P(0x1);
        if (sym_eq(symbol, "GetGeoInfoA")) P(0x4);
        if (sym_eq(symbol, "SHRegGetUSValueA") ||
            sym_eq(symbol, "SHRegGetUSValueW")) P(0xbe);
    }
    // run392 MUGEN modules: pthread keys are guest pointer VALUES
    // (side-table keys), never translated; SDL handles likewise.
    if (mod_eq(module, "pthreadvc2")) P(0x0);
    if (mod_eq(module, "libresample")) {
        // slots: handle, factor lo/hi, in, inLen, last, inUsed, out,
        // outLen -> pointer slots in/inUsed/out = bits 3/6/7.
        if (sym_eq(symbol, "resample_process")) P(0xC8);
        P(0x0);
    }
    if (mod_eq(module, "sdl")) {
        if (sym_eq(symbol, "SDL_PollEvent") ||
            sym_eq(symbol, "SDL_GetWMInfo") ||
            sym_eq(symbol, "SDL_getenv") ||
            sym_eq(symbol, "SDL_putenv") ||
            sym_eq(symbol, "SDL_RWFromMem") ||
            sym_eq(symbol, "SDL_RWFromFP") ||
            sym_eq(symbol, "SDL_MapRGB")) P(0x1);
        if (sym_eq(symbol, "SDL_strlcpy") ||
            sym_eq(symbol, "SDL_strlcat")) P(0x3);
        P(0x0);
    }
    if (mod_eq(module, "shlwapi")) {
        if (sym_eq(symbol, "PathFindExtensionA") ||
            sym_eq(symbol, "PathFindExtensionW") ||
            sym_eq(symbol, "PathStripToRootA") ||
            sym_eq(symbol, "PathStripToRootW") ||
            sym_eq(symbol, "PathIsUNCA") || sym_eq(symbol, "PathIsUNCW"))
            P(0x1);
    }
    if (mod_eq(module, "advapi32")) {
        if (sym_eq(symbol, "RegQueryValueA") ||
            sym_eq(symbol, "RegQueryValueW")) P(0xE);
    }
    if (mod_eq(module, "oleaut32")) {
        if (sym_eq(symbol, "LoadTypeLib") || sym_eq(symbol, "#161")) P(0x3);
        if (sym_eq(symbol, "SystemTimeToVariantTime") ||
            sym_eq(symbol, "#184")) P(0x3);
        if (sym_eq(symbol, "OleCreateFontIndirect") ||
            sym_eq(symbol, "#420")) P(0x7);
    }
    if (mod_eq(module, "opengl32")) {
        // Scalar integers can resemble guest addresses. Only vector forms point into guest RAM.
        if (symbol) {
            const char* tail = !strncmp(symbol,"glVertex",8) ? symbol+8 :
                               !strncmp(symbol,"glTexCoord",10) ? symbol+10 :
                               !strncmp(symbol,"glRasterPos",11) ? symbol+11 : nullptr;
            if (tail && tail[0] >= '1' && tail[0] <= '4' && tail[1] && strchr("dfis",tail[1])) {
                if (!strcmp(tail+2, "v")) P(1);
                if (!tail[2]) P(0);
            }
        }
        if (sym_eq(symbol, "glUniform1uiv") || sym_eq(symbol, "glUniform2uiv") ||
            sym_eq(symbol, "glUniform3uiv") || sym_eq(symbol, "glUniform4uiv") ||
            sym_eq(symbol, "glUniform2iv") || sym_eq(symbol, "glUniform3iv") ||
            sym_eq(symbol, "glUniform4iv") || sym_eq(symbol, "glGetUniformiv") ||
            sym_eq(symbol, "glGetUniformfv") || sym_eq(symbol, "glGetUniformuiv") ||
            sym_eq(symbol, "glTexParameterIiv") ||
            sym_eq(symbol, "glTexParameterIuiv") ||
            sym_eq(symbol, "glGetTexParameterIiv") ||
            sym_eq(symbol, "glGetTexParameterIuiv")) P(0x4);
        if (sym_eq(symbol, "glUniform1ui") || sym_eq(symbol, "glUniform2ui") ||
            sym_eq(symbol, "glUniform3ui") || sym_eq(symbol, "glUniform4ui")) P(0x0);
        if (sym_eq(symbol, "glDeleteRenderbuffersEXT") || sym_eq(symbol, "glDeleteRenderbuffers")) P(2);
        if (sym_eq(symbol, "glGetRenderbufferParameterivEXT") || sym_eq(symbol, "glGetRenderbufferParameteriv")) P(4);
        if (sym_eq(symbol, "glBlitFramebufferEXT") || sym_eq(symbol, "glBlitFramebuffer")) P(0);
        if (sym_eq(symbol, "wglCreateContextAttribsARB")) P(0x4);
        if (sym_eq(symbol, "wglCreateContext") || sym_eq(symbol, "wglCreateLayerContext") ||
            sym_eq(symbol, "wglDeleteContext") || sym_eq(symbol, "wglMakeCurrent") ||
            sym_eq(symbol, "wglShareLists") || sym_eq(symbol, "wglCopyContext") ||
            sym_eq(symbol, "wglSwapBuffers") || sym_eq(symbol, "wglSwapLayerBuffers")) P(0x0);
    }
    if (mod_eq(module, "advapi32")) {
        // run388: ACL/SID, ETW handle-out/name/properties/logfile slots.
        if (sym_eq(symbol, "IsValidAcl")) P(0x1);
        if (sym_eq(symbol, "AddMandatoryAce")) P(0x11);
        if (sym_eq(symbol, "StartTraceW")) P(0x7);
        if (sym_eq(symbol, "ControlTraceW")) P(0x6);
        if (sym_eq(symbol, "OpenTraceW")) P(0x1);
        if (sym_eq(symbol, "ProcessTrace")) P(0xD);
        if (sym_eq(symbol, "CloseTrace")) P(0x0);
        if (sym_eq(symbol, "RegOpenKeyExA") || sym_eq(symbol, "RegOpenKeyExW")) P(0x2);
        if (sym_eq(symbol, "RegQueryValueExA") || sym_eq(symbol, "RegQueryValueExW")) P(0x32);
        if (sym_eq(symbol, "RegSetValueExA") || sym_eq(symbol, "RegSetValueExW")) P(0x12);
        if (sym_eq(symbol, "RegCreateKeyExA") || sym_eq(symbol, "RegCreateKeyExW")) P(0x2);
    }
    if (mod_eq(module, "msvcrt") || mod_eq(module, "ucrtbase")) {
        if (sym_eq(symbol, "printf")) P(0x1);
        if (sym_eq(symbol, "sprintf")) P(0x3);
        if (sym_eq(symbol, "snprintf")) P(0x5);
        if (sym_eq(symbol, "vsprintf")) P(0x7);
        if (sym_eq(symbol, "wsprintf")) P(0x1);
        if (sym_eq(symbol, "strlen") || sym_eq(symbol, "strcmp") ||
            sym_eq(symbol, "strcpy") || sym_eq(symbol, "memcpy") ||
            sym_eq(symbol, "memset")) P(0x3);
    }
    // Time formatting takes guest pointers (buf, fmt, tm) that the
    // page-mapped heuristic misses when the format string lives in a
    // high-VA image (>= 0x80000000, above the heuristic's 2GB line) or
    // in a buffer the guest allocated but never touched; the host CRT
    // then faults reading the raw guest VA (SORRv52 strftime ->
    // expand_time +0x39e, telemetry run 44). Same hole for the
    // one-pointer time functions. x86_ansi_crt covers every CRT
    // generation that shares these bridges (msvcrt, ucrtbase,
    // msvcr80/90/100/110/120, api-ms-win-crt-*).
    if (x86_ansi_crt(module)) {
        if (sym_eq(symbol, "strftime") || sym_eq(symbol, "wcsftime")) P(0xD);
        if (sym_eq(symbol, "_time64")) P(0x1);
        if (sym_eq(symbol, "_gmtime64") || sym_eq(symbol, "_localtime64")) P(0x1);
    }
    if (mod_eq(module, "msvcrt")) {
        if (sym_eq(symbol, "_telli64")) P(0x0);
        if (sym_eq(symbol, "_ultoa")) P(0x2);
        if (sym_eq(symbol, "strspn")) P(0x3);
    }
    // httpapi server (bridge_httpapi): pointer slots only; queue
    // handles / session / group / request IDs are small integers.
    if (mod_eq(module, "httpapi")) {
        if (sym_eq(symbol, "HttpInitialize")) P(0x0);
        if (sym_eq(symbol, "HttpTerminate")) P(0x0);
        if (sym_eq(symbol, "HttpCreateHttpHandle")) P(0x1);
        if (sym_eq(symbol, "HttpCreateRequestQueue")) P(0x16);
        if (sym_eq(symbol, "HttpCloseRequestQueue")) P(0x0);
        if (sym_eq(symbol, "HttpShutdownRequestQueue")) P(0x0);
        if (sym_eq(symbol, "HttpCreateServerSession")) P(0x2);
        if (sym_eq(symbol, "HttpCloseServerSession")) P(0x0);
        if (sym_eq(symbol, "HttpCreateUrlGroup")) P(0x4);
        if (sym_eq(symbol, "HttpCloseUrlGroup")) P(0x0);
        if (sym_eq(symbol, "HttpAddUrlToUrlGroup")) P(0x4);
        if (sym_eq(symbol, "HttpRemoveUrlFromUrlGroup")) P(0x4);
        if (sym_eq(symbol, "HttpAddUrl")) P(0x2);
        if (sym_eq(symbol, "HttpRemoveUrl")) P(0x2);
        if (sym_eq(symbol, "HttpReceiveHttpRequest")) P(0xD0);
        if (sym_eq(symbol, "HttpReceiveRequestEntityBody")) P(0xD0);
        if (sym_eq(symbol, "HttpSendHttpResponse")) P(0x6F0);
        if (sym_eq(symbol, "HttpSendResponseEntityBody")) P(0x1E0);
        if (sym_eq(symbol, "HttpCancelHttpRequest")) P(0x8);
        if (sym_eq(symbol, "HttpWaitForDisconnect")) P(0x8);
        if (sym_eq(symbol, "HttpSetUrlGroupProperty")) P(0x8);
        if (sym_eq(symbol, "HttpQueryUrlGroupProperty")) P(0x28);
        if (sym_eq(symbol, "HttpSetServerSessionProperty")) P(0x8);
        if (sym_eq(symbol, "HttpQueryServerSessionProperty")) P(0x28);
        if (sym_eq(symbol, "HttpSetRequestQueueProperty")) P(0x4);
        if (sym_eq(symbol, "HttpQueryRequestQueueProperty")) P(0x14);
    }
    if (mod_eq(module, "winmm") || mod_eq(module, "winmmbase")) {
        if (sym_eq(symbol, "mciGetErrorStringA") || sym_eq(symbol, "mciGetErrorStringW") ||
            sym_eq(symbol, "midiOutGetErrorTextA") ||
            sym_eq(symbol, "midiOutGetErrorTextW")) P(0x2);
    }
    #undef P
    // Heuristic: a value in user space that lands on a committed page is
    // treated as a data pointer. Small integers and sizes stay untouched.
    uint32_t m = 0;
    if (!ctx->mem.base) return 0;
    for (int i = 0; i < nargs; i++) {
        uint32_t v = args[i];
        if (v >= 0x10000u && v < 0x80000000u &&
            x86_page_mapped(ctx, v >> X86_PAGE_SHIFT)) {
            m |= (1u << i);
        }
    }
    return m;
}

// ---- 32-bit runtime loading: LoadLibrary / GetProcAddress / GetModuleHandle --
// A 32-bit Windows guest resolves most of its imports at RUNTIME:
// LoadLibraryExW("api-ms-win-core-synch-l1-2-0") then GetProcAddress. Both
// halves must answer in GUEST terms, or the CRT's _initterm loop ends up
// calling truncated host pointers (that was the OpenTTD __fastfail):
//   * the module handle is a small integer the guest can store and pass back
//     (a host module pointer does not survive 32 bits),
//   * the returned address is a guest VA. For a 64-bit bridge function that is
//     a TRAP (0xF0000000 + 4*N), which x86_trap_dispatch turns back into a
//     bridge call using the guest's own stacked arguments. Guest code inside an
//     already-mapped PE32 image keeps its real VA -- pe_loader binds those.
extern "C" uint32_t trt_pe32_bind_dynamic(const char* module, const char* symbol,
                                          uint32_t ordinal, void* host_fn);

#define X86_MOD_HANDLE_BASE 0x00010001u
#define X86_MOD_MAX 256
static struct x86_mod_entry { uint32_t h; char name[80]; } g_x86_mods[X86_MOD_MAX];
static int g_x86_mod_count = 0;
static std::mutex g_x86_mod_mtx;

static const char* x86_mod_name(uint32_t h) {
    std::lock_guard<std::mutex> lk(g_x86_mod_mtx);
    for (int i = 0; i < g_x86_mod_count; i++)
        if (g_x86_mods[i].h == h) return g_x86_mods[i].name;
    return nullptr;
}

// Find (or mint) the 32-bit handle for a module name. Handles are dense small
// integers so they round-trip through a 32-bit register untouched.
static uint32_t x86_mod_handle(const char* name) {
    if (!name || !name[0]) return 0;
    std::lock_guard<std::mutex> lk(g_x86_mod_mtx);
    for (int i = 0; i < g_x86_mod_count; i++)
        if (strcasecmp(g_x86_mods[i].name, name) == 0) return g_x86_mods[i].h;
    if (g_x86_mod_count >= X86_MOD_MAX) return 0;
    x86_mod_entry& e = g_x86_mods[g_x86_mod_count];
    e.h = X86_MOD_HANDLE_BASE + (uint32_t)g_x86_mod_count;
    snprintf(e.name, sizeof(e.name), "%s", name);
    g_x86_mod_count++;
    return e.h;
}

static bool x86_read_cstr(x86_context* ctx, uint32_t va, char* out, size_t cap) {
    if (!ctx->mem.base || !va || cap == 0) return false;
    for (size_t i = 0; i + 1 < cap; i++) {
        const char c = (char)x86_mem_read8(ctx, va + (uint32_t)i);
        out[i] = c;
        if (!c) return true;
    }
    out[cap - 1] = 0;
    return true;
}

static bool x86_read_wstr(x86_context* ctx, uint32_t va, char* out, size_t cap) {
    if (!ctx->mem.base || !va || cap == 0) return false;
    for (size_t i = 0; i + 1 < cap; i++) {
        const uint16_t c = x86_mem_read16(ctx, va + (uint32_t)(i * 2));
        out[i] = (c < 0x80) ? (char)c : '?';
        if (!c) return true;
    }
    out[cap - 1] = 0;
    return true;
}

// Resolve a symbol for a 32-bit guest. api-set / ext-ms forwarder names carry
// no implementations of their own; the real entry point lives in
// kernelbase/kernel32, which is where the bridges are registered.
// `resolved_module` receives the module that actually supplied the function.
// That matters beyond diagnostics: the trap is registered under the resolved
// name, so the stdcall arg-count database (keyed on kernel32/user32/...) finds
// the symbol. Registered under an api-set name it would be a NAMED GAP and the
// 4-arg default would shift the guest stack.
static void* x86_resolve_dynamic(const char* module, const char* symbol,
                                 uint32_t ordinal, const char** resolved_module) {
    // An api-set contract ("api-ms-win-core-synch-l1-2-0") is a forwarding
    // name. Resolve through its real target AND bind the trap under that
    // target name, so the arg-count database finds it.
    if (const char* target = trt_apiset_target(module)) module = target;
    if (resolved_module) *resolved_module = module;
    if (!ordinal) {
        if (void* intrinsic = trt_pe32_crt_intrinsic(module, symbol)) return intrinsic;
    }
    if (mod_eq(module, "msvcr100") && (ordinal || !x86_vc10_guest_export(symbol))) return nullptr;
    void* fn = trt_resolve_export(module, symbol, (unsigned short)ordinal);
    if (fn) return fn;
    if (strncasecmp(module, "api-ms-win", 10) == 0 ||
        strncasecmp(module, "ext-ms-win", 10) == 0) {
        static const char* kForwards[] = {"kernel32", "kernelbase", "ntdll", nullptr};
        for (int i = 0; kForwards[i]; i++) {
            fn = trt_resolve_export(kForwards[i], symbol, (unsigned short)ordinal);
            if (fn) {
                if (resolved_module) *resolved_module = kForwards[i];
                return fn;
            }
        }
    }
    return nullptr;
}

static bool x86_nt_span(x86_context* ctx, u32 address, u32 count) {
    return address != 0 && count != 0 && uint64_t(address) + count <= 0x100000000ull &&
           x86_span_mapped(ctx, address, count);
}

// Validate text in the guest reservation before giving it to a host CRT or
// handing off an environment block to the virtual process bridge.
static bool x86_process_text(x86_context* ctx, u32 va, bool wide, bool environment) {
    if (!va) return true;
    const u32 stride = wide ? sizeof(u16) : 1;
    const u64 arena_end = 1ull << 32;
    const u64 end = environment && wide ? arena_end
                         : std::min<u64>(arena_end, u64(va) + 32767ull * stride);
    bool previous_zero = false;
    for (u64 at = va; at + stride <= end; at += stride) {
        if (!x86_nt_span(ctx, (u32)at, stride)) return false;
        const bool zero = wide ? x86_mem_read16(ctx, (u32)at) == 0
                               : x86_mem_read8(ctx, (u32)at) == 0;
        if (zero && (!environment || previous_zero)) return true;
        previous_zero = zero;
    }
    return false;
}

template<class Char>
static int x86_process_call(x86_context* ctx, void* fn, const u32* args, void* result) {
    using create_fn = int (TRT_GUEST_ABI *)(const Char*, Char*, void*, void*, int, u32,
                                            void*, const Char*, const void*, void*);
    const auto at = [&](u32 va) -> u8* { return va ? ctx->mem.base + va : nullptr; };
    return reinterpret_cast<create_fn>(fn)(reinterpret_cast<const Char*>(at(args[0])),
        reinterpret_cast<Char*>(at(args[1])), nullptr, nullptr, (int)args[4], args[5],
        at(args[6]), reinterpret_cast<const Char*>(at(args[7])), nullptr, result);
}

static bool x86_kernel_module(const char* module) {
    if (!module) return false;
    if (mod_eq(module, "kernel32") || mod_eq(module, "kernelbase") ||
        mod_eq(module, "kernel32legacy")) return true;
    const char* target = trt_apiset_target(module);
    return target && mod_eq(target, "kernel32");
}

static int x86_create_process(x86_context* ctx, const char* module, const char* symbol,
                              const u32* args, u32* out) {
    if (!symbol) return 0;
    const bool wide = sym_eq(symbol, "CreateProcessW");
    if ((!wide && !sym_eq(symbol, "CreateProcessA")) || !x86_kernel_module(module)) return 0;

    *out = 0;
    constexpr u32 k_startup_info_size = 68;
    constexpr u32 k_process_info_size = 16;
    if (!ctx->mem.base || !x86_nt_span(ctx, args[8], k_startup_info_size) ||
        x86_mem_read32(ctx, args[8]) < k_startup_info_size ||
        !x86_nt_span(ctx, args[9], k_process_info_size) || (!args[0] && !args[1])) {
        ctx->last_error = 87;
        return 1;
    }
    if (!x86_process_text(ctx, args[0], wide, false) ||
        !x86_process_text(ctx, args[1], wide, false) ||
        !x86_process_text(ctx, args[7], wide, false) ||
        !x86_process_text(ctx, args[6], (args[5] & 0x400u) != 0, true)) {
        ctx->last_error = 87;
        return 1;
    }
    void* fn = trt_resolve_export("kernel32.dll", symbol, 0);
    if (!fn || (args[5] & 0x80000u /*EXTENDED_STARTUPINFO_PRESENT*/)) {
        ctx->last_error = 50; // ERROR_NOT_SUPPORTED
        return 1;
    }

    struct { u64 process, thread; u32 process_id, thread_id; } pi{};
    static_assert(sizeof(pi) == 24, "Win64 PROCESS_INFORMATION");
    const int ok = wide ? x86_process_call<u16>(ctx, fn, args, &pi)
                        : x86_process_call<char>(ctx, fn, args, &pi);
    if (!ok) ctx->last_error = (int)trt_GetLastError();
    x86_mem_write32(ctx, args[9], (u32)pi.process);
    x86_mem_write32(ctx, args[9] + 4, (u32)pi.thread);
    x86_mem_write32(ctx, args[9] + 8, pi.process_id);
    x86_mem_write32(ctx, args[9] + 12, pi.thread_id);
    *out = ok != 0;
    return 1;
}

struct x86_nt_wide {
    u16 length, maximum;
    const u16* buffer;
};

static bool x86_nt_read_wide(x86_context* ctx, u32 address, x86_nt_wide* dest) {
    if (!x86_nt_span(ctx, address, 8)) return false;
    dest->length = x86_mem_read16(ctx, address);
    dest->maximum = x86_mem_read16(ctx, address + 2);
    const u32 text = x86_mem_read32(ctx, address + 4);
    dest->buffer = nullptr;
    if (!dest->length) return true;
    if (!x86_nt_span(ctx, text, dest->length)) return false;
    dest->buffer = reinterpret_cast<const u16*>(ctx->mem.base + text);
    return true;
}

static int x86_nt_file32(x86_context* ctx, const char* module, const char* symbol,
                         const u32* args, u32* out) {
    if (!mod_eq(module, "ntdll")) return 0;
    const bool query = sym_eq(symbol, "NtQueryDirectoryFile") ||
                       sym_eq(symbol, "ZwQueryDirectoryFile");
    const bool query_ex = sym_eq(symbol, "NtQueryDirectoryFileEx") ||
                          sym_eq(symbol, "ZwQueryDirectoryFileEx");
    const bool open = sym_eq(symbol, "NtOpenFile") || sym_eq(symbol, "ZwOpenFile");
    if (!query && !query_ex && !open && !sym_eq(symbol, "NtCreateFile")) return 0;
    constexpr u32 invalid = 0xC000000Du;
    const u32 iosb_address = args[(query || query_ex) ? 4 : 3];
    if (!x86_nt_span(ctx, iosb_address, 8)) { *out = invalid; return 1; }
    struct { u64 status, information; } iosb{invalid, 0};
    const auto finish = [&] {
        x86_mem_write32(ctx, iosb_address, static_cast<u32>(iosb.status));
        x86_mem_write32(ctx, iosb_address + 4, static_cast<u32>(iosb.information));
        *out = static_cast<u32>(iosb.status);
        return 1;
    };
    auto* target = trt_resolve_export("ntdll.dll", symbol, 0);
    if (!target) { iosb.status = 0xC0000002u; return finish(); }
    auto handle = [](u32 value) { return reinterpret_cast<void*>(uintptr_t(value)); };
    if (query || query_ex) {
        x86_nt_wide mask{};
        if (!x86_nt_span(ctx, args[5], args[6]) ||
            (args[9] && !x86_nt_read_wide(ctx, args[9], &mask))) return finish();
        auto* buffer = ctx->mem.base + args[5];
        if (query_ex) {
            using fn = u32 (TRT_GUEST_ABI *)(void*, void*, void*, void*, void*, void*,
                                              u32, u32, u32, const void*);
            iosb.status = reinterpret_cast<fn>(target)(
                handle(args[0]), handle(args[1]), handle(args[2]), nullptr, &iosb, buffer,
                args[6], args[7], args[8], args[9] ? &mask : nullptr);
        } else {
            using fn = u32 (TRT_GUEST_ABI *)(void*, void*, void*, void*, void*, void*,
                                              u32, u32, u8, const void*, u8);
            iosb.status = reinterpret_cast<fn>(target)(
                handle(args[0]), handle(args[1]), handle(args[2]), nullptr, &iosb, buffer,
                args[6], args[7], static_cast<u8>(args[8]), args[9] ? &mask : nullptr,
                static_cast<u8>(args[10]));
        }
        return finish();
    }

    if (!x86_nt_span(ctx, args[0], 4) || !x86_nt_span(ctx, args[2], 24) ||
        x86_mem_read32(ctx, args[2]) < 24) return finish();
    x86_mem_write32(ctx, args[0], 0);
    x86_nt_wide path{};
    if (!x86_nt_read_wide(ctx, x86_mem_read32(ctx, args[2] + 8), &path))
        return finish();
    struct attributes {
        u32 length;
        void* root;
        x86_nt_wide* path;
        u32 flags;
        void* security;
        void* qos;
    } attributes{sizeof(struct attributes), handle(x86_mem_read32(ctx, args[2] + 4)),
                 &path, x86_mem_read32(ctx, args[2] + 12), nullptr, nullptr};
    void* result = nullptr;
    if (open) {
        using fn = u32 (TRT_GUEST_ABI *)(void**, u32, void*, void*, u32, u32);
        iosb.status = reinterpret_cast<fn>(target)(
            &result, args[1], &attributes, &iosb, args[4], args[5]);
    } else {
        const i64* allocation = nullptr;
        void* ea = nullptr;
        if (args[4]) {
            if (!x86_nt_span(ctx, args[4], sizeof(i64))) return finish();
            allocation = reinterpret_cast<const i64*>(ctx->mem.base + args[4]);
        }
        if (args[10]) {
            if (!x86_nt_span(ctx, args[9], args[10])) return finish();
            ea = ctx->mem.base + args[9];
        }
        using fn = u32 (TRT_GUEST_ABI *)(void**, u32, void*, void*, const i64*,
                                          u32, u32, u32, u32, void*, u32);
        iosb.status = reinterpret_cast<fn>(target)(
            &result, args[1], &attributes, &iosb, allocation, args[5], args[6],
            args[7], args[8], ea, args[10]);
    }
    x86_mem_write32(ctx, args[0], static_cast<u32>(uintptr_t(result)));
    return finish();
}

static const char* x86_mod_basename(const char* name) {
    if (!name) return "";
    const char* s1 = strrchr(name, '/');
    const char* s2 = strrchr(name, '\\');
    const char* p = s1 > s2 ? s1 : s2;
    return p ? (p + 1) : name;
}

static bool x86_is_os_or_bridge_module(const char* name) {
    const char* base = x86_mod_basename(name);
    if (!base || !base[0]) return true;
    if (trt_apiset_is_contract(base)) return true;
    static const char* const k_os_mods[] = {
        "kernel32", "kernel32.dll",
        "kernelbase", "kernelbase.dll",
        "ntdll", "ntdll.dll",
        "user32", "user32.dll",
        "gdi32", "gdi32.dll",
        "advapi32", "advapi32.dll",
        "ole32", "ole32.dll",
        "oleaut32", "oleaut32.dll",
        "shell32", "shell32.dll",
        "shlwapi", "shlwapi.dll",
        "ws2_32", "ws2_32.dll",
        "wsock32", "wsock32.dll",
        "winmm", "winmm.dll",
        "version", "version.dll",
        "comdlg32", "comdlg32.dll",
        "comctl32", "comctl32.dll",
        "imm32", "imm32.dll",
        "setupapi", "setupapi.dll",
        "cfgmgr32", "cfgmgr32.dll",
        "winhttp", "winhttp.dll",
        "wininet", "wininet.dll",
        "crypt32", "crypt32.dll",
        "bcrypt", "bcrypt.dll",
        "ncrypt", "ncrypt.dll",
        "secur32", "secur32.dll",
        "userenv", "userenv.dll",
        "psapi", "psapi.dll",
        "dbghelp", "dbghelp.dll",
        "iphlpapi", "iphlpapi.dll",
        "netapi32", "netapi32.dll",
        "rpcrt4", "rpcrt4.dll",
        "d3d9", "d3d9.dll",
        "d3d11", "d3d11.dll",
        "dxgi", "dxgi.dll",
        "dinput8", "dinput8.dll",
        "xinput1_3", "xinput1_3.dll",
        "xinput1_4", "xinput1_4.dll",
        "xinput9_1_0", "xinput9_1_0.dll",
        "dsound", "dsound.dll",
        "opengl32", "opengl32.dll",
        "glu32", "glu32.dll",
        "steam_api", "steam_api.dll",
    };
    for (const char* m : k_os_mods) {
        if (strcasecmp(base, m) == 0) return true;
    }
    return false;
}

static void x86_map_pe32_to_ctx(x86_context* ctx, const trt_image* img) {
    if (!ctx || !ctx->mem.base || !img || !img->is_pe32) return;
    if (!img->base || !img->guest_base || !img->size_of_image) return;
    if ((uint64_t)img->guest_base + img->size_of_image > UINT32_MAX) return;
    // Do not use x86_span_mapped here: xg_ensure_reserved marks all 4GB mapped
    // in mem.map up front. Only copy once so runtime writes to .data survive
    // repeat LoadLibrary/GetModuleHandle lookups.
    if (x86_mem_read16(ctx, img->guest_base) != 0x5A4Du) {
        x86_mem_map_host(ctx, img->guest_base, img->base, img->size_of_image);
    }
}

static uint32_t x86_call_stdcall_guest(x86_context* ctx, uint32_t fn,
                                       const uint32_t* args, int nargs) {
    if (!ctx || !ctx->mem.base || !fn || !ctx->regs.esp) return 1;
    const uint32_t saved_eip = ctx->regs.eip;
    const uint32_t saved_esp = ctx->regs.esp;
    const int saved_running = ctx->running;
    const x86_execution_status saved_exec = ctx->execution;
    const uint64_t saved_limit = ctx->insn_limit;

    x86_mem_write8(ctx, 0x7FFD0003u, 0xF4); // HLT return sentinel
    uint32_t sp = saved_esp;
    for (int i = nargs - 1; i >= 0; --i) {
        sp -= 4u;
        x86_mem_write32(ctx, sp, args[i]);
    }
    sp -= 4u;
    x86_mem_write32(ctx, sp, 0x7FFD0003u);

    ctx->regs.esp = sp;
    ctx->regs.eip = fn;
    ctx->running = 1;
    ctx->execution = X86_EXEC_OK;
    ctx->insn_limit = ctx->insn_count + 500000ULL;
    x86_run(ctx);
    const uint32_t ret = ctx->regs.eax;

    const bool clean_ret = (ctx->execution == X86_EXEC_OK && ctx->regs.eip == 0x7FFD0003u);
    ctx->regs.eip = saved_eip;
    ctx->regs.esp = saved_esp;
    ctx->insn_limit = saved_limit;
    if (clean_ret) {
        ctx->running = saved_running;
        ctx->execution = saved_exec;
    }
    return ret;
}

static uint32_t x86_find_or_load_pe32(x86_context* ctx, const char* req_name,
                                      bool allow_disk_load, uint32_t load_flags,
                                      bool* out_mapped_pe32) {
    if (out_mapped_pe32) *out_mapped_pe32 = false;
    const char* base = x86_mod_basename(req_name);
    if (!base || !base[0]) return ctx->image_va;

    char base_with_ext[128];
    if (strchr(base, '.') == nullptr) {
        snprintf(base_with_ext, sizeof(base_with_ext), "%s.dll", base);
    } else {
        snprintf(base_with_ext, sizeof(base_with_ext), "%s", base);
    }

    trt_image* loaded = trt_images_find(base);
    if (!loaded && strcmp(base, base_with_ext) != 0)
        loaded = trt_images_find(base_with_ext);
    if (loaded && loaded->is_pe32 && loaded->guest_base) {
        x86_map_pe32_to_ctx(ctx, loaded);
        if (out_mapped_pe32) *out_mapped_pe32 = true;
        return loaded->guest_base;
    }

    if (allow_disk_load && !x86_is_os_or_bridge_module(base_with_ext)) {
        char host_path[512] = {0};
        if (strpbrk(req_name, "/\\") != nullptr) {
            u16 wreq[260];
            size_t wi = 0;
            for (; req_name[wi] && wi + 1 < 260; ++wi)
                wreq[wi] = (u16)(uint8_t)req_name[wi];
            wreq[wi] = 0;
            if (trt_vfs_resolve_utf16(wreq, host_path, sizeof(host_path)) != 0)
                host_path[0] = 0;
        }
        if (!host_path[0] &&
            trt_runtime_find_dll(base, host_path, sizeof(host_path)) != 0) {
            host_path[0] = 0;
        }
        if (!host_path[0] && strcmp(base, base_with_ext) != 0 &&
            trt_runtime_find_dll(base_with_ext, host_path, sizeof(host_path)) != 0) {
            host_path[0] = 0;
        }
        if (host_path[0]) {
            const int prev_count = trt_images_count();
            // Do not pass run_entry=1 on PE32: trt_load_pe's native entry call
            // assumes host x64 code. Run DllMain in x86 interpreter below.
            trt_image* img = trt_load_pe(host_path, base_with_ext, 0);
            if (img && img->is_pe32 && img->guest_base) {
                const int now_count = trt_images_count();
                for (int i = prev_count; i < now_count; ++i)
                    x86_map_pe32_to_ctx(ctx, trt_images_nth(i));
                x86_map_pe32_to_ctx(ctx, img);
                // 0x62 = DONT_RESOLVE_DLL_REFERENCES | LOAD_LIBRARY_AS_DATAFILE*
                if ((load_flags & 0x62u) == 0 && img->entry_rva != 0 && ctx->regs.esp != 0) {
                    const uint32_t dm_args[3] = { img->guest_base, 1u, 0u };
                    x86_call_stdcall_guest(ctx, img->guest_base + (uint32_t)img->entry_rva,
                                           dm_args, 3);
                }
                if (out_mapped_pe32) *out_mapped_pe32 = true;
                return img->guest_base;
            }
            // Found on disk but did not load as a PE32 image: say so
            // instead of silently handing out a synthetic handle.
            char ll[256];
            snprintf(ll, sizeof(ll),
                     "x86: find_or_load_pe32: \"%s\" found on disk but load failed; synthetic handle",
                     base_with_ext);
            if (ctx->log) ctx->log(ll);
        } else {
            // No disk image found for this module: the synthetic handle
            // below is a placeholder, not a loaded DLL. (This is the
            // FNAF diagnostic gap: was mmfs2.dll even found?)
            // Only the LoadLibrary path reaches here with
            // allow_disk_load=true, so this cannot spam per import.
            char ll[256];
            snprintf(ll, sizeof(ll),
                     "x86: find_or_load_pe32: \"%s\" not found on disk; synthetic handle",
                     base_with_ext);
            if (ctx->log) ctx->log(ll);
        }
    }

    return x86_mod_handle(base_with_ext);
}

// ---- 32-bit worker threads (CreateThread / _beginthreadex / Wait*) ----
struct x86_thread_entry {
    std::mutex mtx;
    std::condition_variable cv;
    x86_context* parent = nullptr;
    uint32_t handle = 0;
    uint32_t tid = 0;
    uint32_t entry_va = 0;
    uint32_t param = 0;
    uint32_t stack_base = 0;
    uint32_t stack_size = 0;
    uint32_t teb_base = 0;
    uint32_t exit_code = 259u; // STILL_ACTIVE
    int suspend_count = 0;
    bool done = false;
    bool handle_closed = false;
};

static std::mutex g_x86_thread_mtx;
static constexpr size_t kX86MaxThreads = 128;
static std::shared_ptr<x86_thread_entry> g_x86_threads[kX86MaxThreads];
static uint32_t g_x86_next_thread_handle = 0x5C000001u;
static std::atomic<uint32_t> g_x86_next_tid{0x4100u};

static std::shared_ptr<x86_thread_entry> x86_find_thread(uint32_t handle) {
    if (handle < 0x5C000001u) return nullptr;
    std::lock_guard<std::mutex> lk(g_x86_thread_mtx);
    for (size_t i = 0; i < kX86MaxThreads; ++i) {
        if (g_x86_threads[i] && g_x86_threads[i]->handle == handle &&
            !g_x86_threads[i]->handle_closed) {
            return g_x86_threads[i];
        }
    }
    return nullptr;
}

static uint32_t x86_spawn_thread(x86_context* ctx, uint32_t req_stack,
                                 uint32_t entry_va, uint32_t param,
                                 uint32_t flags, uint32_t tid_out_va) {
    if (!ctx || !ctx->mem.base || !entry_va) return 0;
    const uint32_t stack_sz = (req_stack >= 0x10000u && req_stack <= 0x400000u)
                                  ? req_stack : 0x10000u;
    const uint32_t stack_base = x86_guest_alloc(ctx, stack_sz, 1);
    if (!stack_base) return 0;
    const uint32_t teb_base = x86_guest_alloc(ctx, 0x1000u, 1);
    if (!teb_base) {
        x86_guest_free(ctx, stack_base);
        return 0;
    }

    auto st = std::make_shared<x86_thread_entry>();
    st->parent = ctx;
    st->tid = g_x86_next_tid.fetch_add(1u);
    st->entry_va = entry_va;
    st->param = param;
    st->stack_base = stack_base;
    st->stack_size = stack_sz;
    st->teb_base = teb_base;
    st->suspend_count = (flags & 0x4u) ? 1 : 0; // CREATE_SUSPENDED

    // Pre-populate guest stack, TEB, and HLT sentinel before spawning host thread.
    x86_mem_write8(ctx, 0x7FFD0002u, 0xF4);
    const uint32_t sp = stack_base + stack_sz - 16u;
    x86_mem_write32(ctx, sp, 0x7FFD0002u);
    x86_mem_write32(ctx, sp + 4u, param);
    x86_mem_write32(ctx, teb_base + 0x00u, 0xFFFFFFFFu); // SEH chain end
    x86_mem_write32(ctx, teb_base + 0x04u, stack_base + stack_sz);
    x86_mem_write32(ctx, teb_base + 0x08u, stack_base);
    x86_mem_write32(ctx, teb_base + 0x18u, teb_base);
    x86_mem_write32(ctx, teb_base + 0x24u, st->tid);
    x86_mem_write32(ctx, teb_base + 0x30u, 0x7FFDF000u);

    {
        std::lock_guard<std::mutex> lk(g_x86_thread_mtx);
        size_t slot = kX86MaxThreads;
        for (size_t i = 0; i < kX86MaxThreads; ++i) {
            if (!g_x86_threads[i] || (g_x86_threads[i]->handle_closed && g_x86_threads[i]->done)) {
                slot = i;
                break;
            }
        }
        if (slot == kX86MaxThreads) {
            x86_guest_free(ctx, stack_base);
            x86_guest_free(ctx, teb_base);
            return 0;
        }
        st->handle = g_x86_next_thread_handle++;
        if (g_x86_next_thread_handle < 0x5C000001u) g_x86_next_thread_handle = 0x5C000001u;
        g_x86_threads[slot] = st;
    }

    if (tid_out_va) x86_mem_write32(ctx, tid_out_va, st->tid);

    std::thread([st, sp]() {
        {
            std::unique_lock<std::mutex> lk(st->mtx);
            st->cv.wait(lk, [&] { return st->suspend_count == 0; });
        }
        x86_context child = {};
        child.mem = st->parent->mem;
        // Share the teardown flag: the parent's x86_mem_free sets it and
        // waits for this thread, so the arena is never released under it
        // (Shadow Warrior host fault tiramisu.exe+0x5aa790).
        child.stop_flag = st->parent->stop_flag;
        child.image_base = st->parent->image_base;
        child.image_size = st->parent->image_size;
        child.image_va = st->parent->image_va;
        child.jit_enabled = st->parent->jit_enabled;
        child.log = st->parent->log;
        child.insn_limit = st->parent->insn_limit ? st->parent->insn_limit : 10000000ULL;
        child.regs.fpu_cw = 0x037Fu;
        for (int i = 0; i < 8; ++i) child.regs.fpu_tags[i] = 3;
        child.regs.fs_base = st->teb_base;
        child.regs.esp = sp;
        child.regs.ebp = sp;
        child.regs.eip = st->entry_va;

        x86_run(&child);
        if (child.jit_cache) x86_jit_free(&child);

        x86_guest_free(st->parent, st->stack_base);
        x86_guest_free(st->parent, st->teb_base);
        {
            std::lock_guard<std::mutex> lk(st->mtx);
            st->exit_code = child.regs.eax;
            st->done = true;
        }
        st->cv.notify_all();
    }).detach();

    return st->handle;
}

static uint32_t x86_wait_thread_ms(const std::shared_ptr<x86_thread_entry>& st, uint32_t ms) {
    std::unique_lock<std::mutex> lk(st->mtx);
    if (st->done) return 0u;
    if (ms == 0xFFFFFFFFu) {
        st->cv.wait(lk, [&] { return st->done; });
        return 0u;
    }
    if (st->cv.wait_for(lk, std::chrono::milliseconds(ms), [&] { return st->done; }))
        return 0u;
    return 0x00000102u; // WAIT_TIMEOUT
}

// Stop every worker thread spawned from `ctx` and wait (bounded) for them
// to finish, so the caller can release the 4GB reservation safely. The
// workers share ctx->stop_flag (see x86_spawn_thread); setting it makes
// their x86_run loop exit at the next block boundary, and each one
// reports done before its child context goes out of scope. The flag is
// only consulted at the top of the run loop: a worker blocked inside a
// host bridge call (Sleep, WaitForSingleObject, ...) does not see it
// until that call returns, so if the 5s deadline expires first the
// release still races, as before, and the timeout is logged. The
// guarantee therefore covers workers executing guest code (the
// Shadow Warrior fault class), not workers parked in a blocking call.
void x86_stop_guest_threads(x86_context* ctx) {
    if (!ctx) return;
    if (ctx->stop_flag) ctx->stop_flag->store(1, std::memory_order_release);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (;;) {
        bool any_live = false;
        {
            std::lock_guard<std::mutex> lk(g_x86_thread_mtx);
            for (size_t i = 0; i < kX86MaxThreads; ++i) {
                const auto& st = g_x86_threads[i];
                if (!st || st->parent != ctx) continue;
                bool done = false;
                {
                    std::lock_guard<std::mutex> slk(st->mtx);
                    done = st->done;
                }
                if (!done) { any_live = true; break; }
            }
        }
        if (!any_live) return;
        if (std::chrono::steady_clock::now() >= deadline) {
            if (ctx->log) ctx->log("x86: teardown timed out waiting for a guest worker thread");
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

static int x86_pe32_thread_runtime(x86_context* ctx, const char* module,
                                   const char* symbol, const uint32_t* args,
                                   uint32_t* out) {
    if (sym_eq(symbol, "CreateThread")) {
        *out = x86_spawn_thread(ctx, args[1], args[2], args[3], args[4], args[5]);
        return 1;
    }
    if ((mod_eq(module, "msvcrt") || mod_eq(module, "ucrtbase")) &&
        (sym_eq(symbol, "_beginthreadex") || sym_eq(symbol, "_beginthread"))) {
        if (sym_eq(symbol, "_beginthreadex"))
            *out = x86_spawn_thread(ctx, args[1], args[2], args[3], args[4], args[5]);
        else
            *out = x86_spawn_thread(ctx, args[1], args[0], args[2], 0u, 0u);
        return 1;
    }
    if (sym_eq(symbol, "ExitThread") || sym_eq(symbol, "_endthreadex") ||
        sym_eq(symbol, "_endthread")) {
        ctx->running = 0;
        ctx->execution = X86_EXEC_OK;
        *out = sym_eq(symbol, "_endthread") ? 0u : args[0];
        return 1;
    }
    if (sym_eq(symbol, "ResumeThread")) {
        auto st = x86_find_thread(args[0]);
        if (!st) return 0;
        int prev = 0;
        {
            std::lock_guard<std::mutex> lk(st->mtx);
            prev = st->suspend_count;
            if (st->suspend_count > 0) st->suspend_count--;
        }
        st->cv.notify_all();
        *out = (uint32_t)prev;
        return 1;
    }
    if (sym_eq(symbol, "SuspendThread")) {
        auto st = x86_find_thread(args[0]);
        if (!st) return 0;
        std::lock_guard<std::mutex> lk(st->mtx);
        int prev = st->suspend_count++;
        *out = (uint32_t)prev;
        return 1;
    }
    if (sym_eq(symbol, "GetExitCodeThread")) {
        auto st = x86_find_thread(args[0]);
        if (!st) return 0;
        uint32_t code = 259u;
        {
            std::lock_guard<std::mutex> lk(st->mtx);
            code = st->done ? st->exit_code : 259u;
        }
        if (args[1]) x86_mem_write32(ctx, args[1], code);
        *out = 1u;
        return 1;
    }
    if (sym_eq(symbol, "WaitForSingleObject") || sym_eq(symbol, "WaitForSingleObjectEx")) {
        auto st = x86_find_thread(args[0]);
        if (!st) return 0;
        *out = x86_wait_thread_ms(st, args[1]);
        return 1;
    }
    if (sym_eq(symbol, "WaitForMultipleObjects")) {
        const uint32_t count = args[0];
        const uint32_t arr_va = args[1];
        const uint32_t wait_all = args[2];
        const uint32_t ms = args[3];
        if (count == 0 || count > 64u || !arr_va) return 0;
        auto first = x86_find_thread(x86_mem_read32(ctx, arr_va));
        if (!first) return 0;
        if (wait_all) {
            for (uint32_t i = 0; i < count; ++i) {
                auto st = x86_find_thread(x86_mem_read32(ctx, arr_va + i * 4u));
                if (st) {
                    const uint32_t wr = x86_wait_thread_ms(st, ms);
                    if (wr != 0u) { *out = wr; return 1; }
                }
            }
            *out = 0u;
            return 1;
        }
        // Poll briefly for any signaled thread.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        for (;;) {
            for (uint32_t i = 0; i < count; ++i) {
                auto st = x86_find_thread(x86_mem_read32(ctx, arr_va + i * 4u));
                if (st) {
                    std::lock_guard<std::mutex> lk(st->mtx);
                    if (st->done) { *out = i; return 1; }
                }
            }
            if (ms != 0xFFFFFFFFu && std::chrono::steady_clock::now() >= deadline) {
                *out = 0x00000102u;
                return 1;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    if (sym_eq(symbol, "CloseHandle")) {
        auto st = x86_find_thread(args[0]);
        if (!st) return 0;
        {
            std::lock_guard<std::mutex> lk(st->mtx);
            st->handle_closed = true;
            if (st->suspend_count > 0) {
                st->suspend_count = 0;
                st->cv.notify_all();
            }
        }
        *out = 1u;
        return 1;
    }
    if (sym_eq(symbol, "GetCurrentThreadId") && ctx->regs.fs_base) {
        const uint32_t tid = x86_mem_read32(ctx, ctx->regs.fs_base + 0x24u);
        if (tid) { *out = tid; return 1; }
    }
    return 0;
}

static u32 x86_acmdln_data(x86_context* ctx);
static u32 x86_daylight_data(x86_context* ctx);
static u32 x86_timezone_data(x86_context* ctx);
static u32 x86_module_proc(x86_context* ctx, u32 module, const char* symbol,
                            u16 ordinal, bool* known) {
    *known = false;
    auto* image = trt_images_by_handle(reinterpret_cast<void*>(uintptr_t(module)));
    if (image && image->is_pe32) {
        *known = true;
        void* fn = trt_pe_find_export(trt_runtime_backend(), nullptr, image, symbol, ordinal);
        if (fn) return image->guest_base + (u32)((uintptr_t)fn - (uintptr_t)image->base);
    }
    const char* name = (module == 0 || module == ctx->image_va) ? nullptr : x86_mod_name(module);
    if (!name) return 0;
    *known = true;
    if (symbol && (mod_eq(name,"msvcr100") || mod_eq(name,"msvcrt")) && !strcmp(symbol,"_acmdln"))
        return x86_acmdln_data(ctx);
    if (symbol && mod_eq(name,"msvcrt") && !strcmp(symbol,"_daylight"))
        return x86_daylight_data(ctx);
    if (symbol && mod_eq(name,"msvcrt") && !strcmp(symbol,"_timezone"))
        return x86_timezone_data(ctx);
    const char* resolved = name;
    void* fn = x86_resolve_dynamic(name, symbol, ordinal, &resolved);
    return fn ? trt_pe32_bind_dynamic(resolved, symbol, ordinal, fn) : 0;
}

static bool x86_crypto32(x86_context* ctx, const char* module, const char* symbol,
                          const u32* args, u32* out) {
    const bool advapi = mod_eq(module, "advapi32");
    const bool import = advapi && sym_eq(symbol, "CryptImportKey");
    const bool encrypt = advapi && sym_eq(symbol, "CryptEncrypt");
    const bool decrypt = advapi && sym_eq(symbol, "CryptDecrypt");
    const bool encode = mod_eq(module, "crypt32") && sym_eq(symbol, "CryptEncodeObject");
    const bool acquire = advapi && (sym_eq(symbol, "CryptAcquireContextA") ||
                                    sym_eq(symbol, "CryptAcquireContextW"));
    if (!(import || encrypt || decrypt || encode || acquire)) return false;
    const auto fail = [&](u32 error = 87u) {
        ctx->last_error = error;
        *out = 0;
        return true;
    };
    const auto pointer = [&](u32 va) -> u8* { return va ? ctx->mem.base + va : nullptr; };
    if (acquire) {
        if (!x86_nt_span(ctx, args[0], 4)) return fail();
        void* provider = nullptr;
        using acquire_fn = int(TRT_GUEST_ABI*)(void**, const void*, const void*, u32, u32);
        const auto fn = reinterpret_cast<acquire_fn>(trt_resolve_export(module, symbol, 0));
        if (!fn || !fn(&provider, nullptr, nullptr, args[3], args[4]))
            return fail(fn ? trt_GetLastError() : 127u);
        x86_mem_write32(ctx, args[0], (u32)reinterpret_cast<uintptr_t>(provider));
        *out = 1;
        return true;
    }
    if (import) {
        if (!x86_nt_span(ctx, args[1], args[2]) || !x86_nt_span(ctx, args[5], 4))
            return fail();
        u64 key = 0;
        *out = trt_CryptImportKey(args[0], pointer(args[1]), args[2], args[3], args[4], &key);
        x86_mem_write32(ctx, args[5], static_cast<u32>(key));
        return *out ? true : fail(trt_GetLastError());
    }
    const u32 length_pointer = args[encode ? 4 : 5];
    if (!x86_nt_span(ctx, length_pointer, 4)) return fail();
    const u32 data_pointer = args[encode ? 3 : 4];
    u32 length = x86_mem_read32(ctx, length_pointer);
    const u32 capacity = encrypt ? args[6] : length;
    if (data_pointer && !x86_nt_span(ctx, data_pointer, std::max(capacity, 1u))) return fail();
    if (encrypt) {
        *out = trt_CryptEncrypt(args[0], args[1], args[2], args[3],
                               pointer(data_pointer), &length, capacity);
    } else if (decrypt) {
        *out = trt_CryptDecrypt(args[0], args[1], args[2], args[3], pointer(data_pointer), &length);
    } else {
        const u32 info = args[2];
        const void* native = nullptr;
        trt_crypt_blob octets{};
        trt_crypt_public_key_info public_key{};
        char oid[257]{};
        auto read_blob = [&](u32 va, trt_crypt_blob& blob) {
            blob.size = x86_mem_read32(ctx, va);
            const u32 bytes = x86_mem_read32(ctx, va + 4);
            if (blob.size && !x86_nt_span(ctx, bytes, blob.size)) return false;
            blob.bytes = pointer(bytes);
            return true;
        };
        switch (args[1]) {
            case 8:
                if (!x86_nt_span(ctx, info, 24) ||
                    !x86_process_text(ctx, x86_mem_read32(ctx, info), false, false) ||
                    !x86_read_cstr(ctx, x86_mem_read32(ctx, info), oid, sizeof(oid)) ||
                    !read_blob(info + 4, public_key.parameters) ||
                    !read_blob(info + 12, public_key.public_key)) return fail();
                public_key.algorithm = oid;
                public_key.unused_bits = x86_mem_read32(ctx, info + 20);
                native = &public_key;
                break;
            case 19: {
                if (!x86_nt_span(ctx, info, 20)) return fail();
                const u32 bits = x86_mem_read32(ctx, info + 12);
                if (bits > 16384 || !x86_nt_span(ctx, info, 20 + bits / 8)) return fail();
                native = pointer(info);
                break;
            }
            case 25:
                if (!x86_nt_span(ctx, info, 8) || !read_blob(info, octets)) return fail();
                native = &octets;
                break;
            default:
                return fail(0x80092004u);  // CRYPT_E_NOT_FOUND
        }
        *out = trt_CryptEncodeObject(args[0], reinterpret_cast<const char*>(uintptr_t(args[1])),
                                     native, pointer(data_pointer), &length);
    }
    x86_mem_write32(ctx, length_pointer, length);
    return *out ? true : fail(trt_GetLastError());
}

static int x86_pe32_runtime(x86_context* ctx, const char* module,
                            const char* symbol, const uint32_t* args,
                            uint32_t* out) {
    if (!ctx->mem.base) return 0;  // 64-bit guest: the classic bridges apply
    if (x86_crypto32(ctx, module, symbol, args, out)) return 1;
    if ((mod_eq(module, "wsock32") || mod_eq(module, "ws2_32")) &&
        (sym_eq(symbol, "inet_ntoa") || sym_eq(symbol, "#12"))) {
        if (!ctx->inet_ntoa_buffer) ctx->inet_ntoa_buffer = x86_guest_alloc(ctx, 16, 0);
        if (ctx->inet_ntoa_buffer)
            memcpy(ctx->mem.base + ctx->inet_ntoa_buffer, trt_ws2_inet_ntoa(args[0]), 16);
        *out = ctx->inet_ntoa_buffer;
        return 1;
    }
    if (mod_eq(module, "ntdll") && sym_eq(symbol, "LdrGetProcedureAddress")) {
        *out = 0xc000000du;  // STATUS_INVALID_PARAMETER
        if (!x86_nt_span(ctx, args[3], 4)) return 1;
        std::string name;
        if (args[1]) {
            if (!x86_nt_span(ctx, args[1], 8)) return 1;
            const u16 length = x86_mem_read16(ctx, args[1]);
            const u16 maximum = x86_mem_read16(ctx, args[1] + 2);
            const u32 buffer = x86_mem_read32(ctx, args[1] + 4);
            if (length > maximum || (length && !x86_nt_span(ctx, buffer, length))) return 1;
            if (length) {
                const char* bytes = reinterpret_cast<const char*>(ctx->mem.base + buffer);
                if (memchr(bytes, '\0', length)) return 1;
                try {
                    name.assign(bytes, length);
                } catch (const std::bad_alloc&) {
                    *out = 0xc0000017u;
                    return 1;
                }
            }
        } else if (!args[2] || args[2] > 0xffff) {
            return 1;
        }
        bool known = false;
        const auto ordinal = args[1] ? 0 : static_cast<u16>(args[2]);
        const u32 address = x86_module_proc(ctx, args[0], args[1] ? name.c_str() : nullptr,
                                            ordinal, &known);
        *out = address ? 0 : known ? 0xc000007au : 0xc0000135u;
        if (address) x86_mem_write32(ctx, args[3], address);
        const char* mod = x86_mod_name(args[0]);
        if (!mod) mod = trt_images_name(reinterpret_cast<void*>(uintptr_t(args[0])));
        trt_ntdll_trace_ldr(mod, args[1] ? name.c_str() : nullptr, ordinal, *out);
        return 1;
    }
    if (x86_toolhelp_module_export(module, symbol)) {
        const bool wide = symbol[strlen(symbol) - 1] == 'W';
        const u32 size = wide ? 1064u : 548u;
        if (!x86_nt_span(ctx, args[1], size)) {
            ctx->last_error = 87; // ERROR_INVALID_PARAMETER
            *out = 0;
            return 1;
        }
        *out = trt_toolhelp_module32_x86(args[0], ctx->mem.base + args[1], wide, symbol[8] == 'F');
        if (!*out) ctx->last_error = (int)trt_GetLastError();
        return 1;
    }
    if (x86_nt_file32(ctx, module, symbol, args, out)) return 1;
    if (x86_pe32_thread_runtime(ctx, module, symbol, args, out)) return 1;

    if (mod_eq(module, "kernel32") && sym_eq(symbol, "ExitProcess")) {
        // An emulated guest can exit without ending the hosting UWP app.
        ctx->running = 0;
        if (args[0]) ctx->execution = X86_EXEC_GUEST_ERROR;
        *out = args[0];
        return 1;
    }
    if (sym_eq(symbol, "GetCommandLineA")) {
        if (!ctx->command_line_a) {
            const char* text = trt_GetCommandLineA();
            const uint32_t size = static_cast<uint32_t>(strlen(text) + 1);
            ctx->command_line_a = x86_guest_alloc(ctx, size, 0);
            if (ctx->command_line_a)
                memcpy(ctx->mem.base + ctx->command_line_a, text, size);
        }
        *out = ctx->command_line_a;
        return 1;
    }
    if (sym_eq(symbol, "GetCommandLineW")) {
        if (!ctx->command_line_w) {
            const u16* text = trt_GetCommandLineW();
            uint32_t length = 0;
            while (text[length]) ++length;
            const uint32_t size = (length + 1) * sizeof(u16);
            ctx->command_line_w = x86_guest_alloc(ctx, size, 0);
            if (ctx->command_line_w)
                memcpy(ctx->mem.base + ctx->command_line_w, text, size);
        }
        *out = ctx->command_line_w;
        return 1;
    }
    if (sym_eq(symbol, "wine_get_version")) {
        const char* ver = "9.0";
        const uint32_t size = static_cast<uint32_t>(strlen(ver) + 1);
        uint32_t va = x86_guest_alloc(ctx, size, 0);
        if (va) memcpy(ctx->mem.base + va, ver, size);
        *out = va;
        return 1;
    }

    // ---- module handles ----
    if (sym_eq(symbol, "GetModuleHandleA") || sym_eq(symbol, "GetModuleHandleW") ||
        sym_eq(symbol, "GetModuleHandleExA") || sym_eq(symbol, "GetModuleHandleExW")) {
        // GetModuleHandleExA(flags, name, out) reports through a pointer and
        // returns a BOOL; the 1-arg form returns the handle.
        char name[260] = {0};
        uint32_t h = 0;
        const bool is_ex = symbol[15] == 'E' && symbol[16] == 'x';
        const bool wide = symbol[strlen(symbol) - 1] == 'W';
        if (!is_ex) {
            if (!args[0]) {
                h = ctx->image_va;
            } else if (wide ? x86_read_wstr(ctx, args[0], name, sizeof(name))
                            : x86_read_cstr(ctx, args[0], name, sizeof(name))) {
                h = x86_find_or_load_pe32(ctx, name, false, 0u, nullptr);
            }
            if (!h && name[0]) {
                // e127log: name the module the guest probed and missed;
                // Unity exit-127 dies right after such a probe and the
                // ring previously held no module name at all.
                char entry[96];
                snprintf(entry, sizeof(entry), "gmh-fail:%.64s",
                         x86_mod_basename(name));
                trt_failed_gpa_record(entry);
            }
            *out = h;
            return 1;
        }
        if (args[0] & 0x4u /*GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS*/) {
            uint32_t addr = args[1];
            const int n = trt_images_count();
            for (int i = 0; i < n; ++i) {
                const trt_image* im = trt_images_nth(i);
                if (im && im->is_pe32 && im->guest_base && im->size_of_image &&
                    addr >= im->guest_base &&
                    addr < im->guest_base + (uint32_t)im->size_of_image) {
                    h = im->guest_base;
                    break;
                }
            }
            if (!h && ctx->image_va && addr >= ctx->image_va &&
                addr < ctx->image_va + (uint32_t)ctx->image_size) {
                h = ctx->image_va;
            }
        } else {
            if (args[1]) {
                if (wide) x86_read_wstr(ctx, args[1], name, sizeof(name));
                else x86_read_cstr(ctx, args[1], name, sizeof(name));
            }
            h = name[0] ? x86_find_or_load_pe32(ctx, name, false, 0u, nullptr) : ctx->image_va;
        }
        if (!h && name[0]) {
            char entry[96];
            snprintf(entry, sizeof(entry), "gmh-fail:%.64s",
                     x86_mod_basename(name));
            trt_failed_gpa_record(entry);
        }
        if (args[2]) x86_mem_write32(ctx, args[2], h);
        *out = h ? 1 : 0;
        return 1;
    }
    if (sym_eq(symbol, "LoadLibraryA") || sym_eq(symbol, "LoadLibraryW") ||
        sym_eq(symbol, "LoadLibraryExA") || sym_eq(symbol, "LoadLibraryExW")) {
        char name[260] = {0};
        const bool wide = symbol[strlen(symbol) - 1] == 'W';
        const uint32_t load_flags = (symbol[11] == 'E') ? args[2] : 0u;
        if (wide) x86_read_wstr(ctx, args[0], name, sizeof(name));
        else x86_read_cstr(ctx, args[0], name, sizeof(name));
        bool mapped_pe32 = false;
        const uint32_t h = x86_find_or_load_pe32(ctx, name, true, load_flags, &mapped_pe32);
        char line[320];
        snprintf(line, sizeof(line),
                 mapped_pe32
                     ? "x86: LoadLibrary(\"%s\") -> mapped PE32 image at 0x%08X"
                     : "x86: LoadLibrary(\"%s\") -> bridge handle 0x%08X",
                 name[0] ? name : "?", h);
        if (ctx->log) ctx->log(line);
        *out = h;
        return 1;
    }
    if (sym_eq(symbol, "FreeLibrary")) {
        *out = 1;
        return 1;
    }
    if (sym_eq(symbol, "FreeLibraryAndExitThread")) {
        ctx->running = 0;
        ctx->execution = X86_EXEC_OK;
        *out = args[1];
        return 1;
    }
    if (sym_eq(symbol, "GetProcAddress")) {
        const u32 handle = args[0];
        char symbol_name[128]{};
        const bool by_ordinal = args[1] < 0x10000u;
        const auto ordinal = by_ordinal ? static_cast<u16>(args[1]) : 0;
        if (!by_ordinal) x86_read_cstr(ctx, args[1], symbol_name, sizeof(symbol_name));
        bool known = false;
        *out = x86_module_proc(ctx, handle, by_ordinal ? nullptr : symbol_name, ordinal, &known);
        if (ctx->log) {
            const char* name = x86_mod_name(handle);
            if (!name) name = trt_images_name(reinterpret_cast<void*>(uintptr_t(handle)));
            char ord[16], line[288];
            snprintf(ord, sizeof(ord), "#%u", unsigned(ordinal));
            const char* display = by_ordinal ? ord : symbol_name;
            if (*out)
                snprintf(line, sizeof(line), "x86: GetProcAddress(%s!%s) -> 0x%08X",
                         name ? name : "?", display, *out);
            else if (known)
                snprintf(line, sizeof(line), "x86: GetProcAddress(%s!%s) -> 0 (NAMED GAP)",
                         name ? name : "?", display);
            else
                snprintf(line, sizeof(line), "x86: GetProcAddress(handle 0x%08X, \"%s\") -> 0 (unknown module)",
                         handle, display);
            ctx->log(line);
        }
        if (!*out) {
            // e127log: the x86 lane must feed the same bounded failed-GPA
            // ring as the native lane, so exit_gpa names x86 misses too.
            const char* rec_mod = x86_mod_name(handle);
            if (!rec_mod) rec_mod = trt_images_name(reinterpret_cast<void*>(uintptr_t(handle)));
            char ord2[16], entry[160];
            snprintf(ord2, sizeof(ord2), "#%u", unsigned(ordinal));
            // An unreadable/empty name pointer leaves symbol_name empty: say so
            // rather than recording a bare "mod!".
            const char* rec_sym = by_ordinal ? ord2 : (symbol_name[0] ? symbol_name : "?");
            if (rec_mod)
                snprintf(entry, sizeof(entry), "%s!%s", rec_mod, rec_sym);
            else
                snprintf(entry, sizeof(entry), "handle=0x%08X!%s", handle, rec_sym);
            trt_failed_gpa_record(entry);
        }
        return 1;
    }
    if (sym_eq(symbol, "GetModuleFileNameA") || sym_eq(symbol, "GetModuleFileNameW")) {
        const uint32_t hmod = args[0];
        const char* nm = nullptr;
        if (!hmod || hmod == ctx->image_va) {
            nm = trt_images_name((void*)(uintptr_t)ctx->image_va);
        } else {
            trt_image* gimg = trt_images_by_handle((void*)(uintptr_t)hmod);
            nm = (gimg && gimg->is_pe32)
                     ? trt_images_name((void*)(uintptr_t)hmod)
                     : x86_mod_name(hmod);
        }
        char text[260];
        snprintf(text, sizeof(text), "%s", nm && nm[0] ? nm : "program.exe");
        const uint32_t cap = args[2];
        const bool wide = symbol[strlen(symbol) - 1] == 'W';
        uint32_t n = 0;
        if (cap > 0) {
            for (; text[n] && n + 1 < cap; n++) {
                if (wide) x86_mem_write16(ctx, args[1] + n * 2, (uint16_t)(uint8_t)text[n]);
                else x86_mem_write8(ctx, args[1] + n, (uint8_t)text[n]);
            }
            if (wide) x86_mem_write16(ctx, args[1] + n * 2, 0);
            else x86_mem_write8(ctx, args[1] + n, 0);
        }
        *out = n;
        return 1;
    }

    // ---- allocators: everything the guest keeps must live in the arena ----
    if (sym_eq(symbol, "GetProcessHeap")) { *out = 1; return 1; }
    if (sym_eq(symbol, "HeapCreate") || sym_eq(symbol, "HeapDestroy")) { *out = 1; return 1; }
    if (sym_eq(symbol, "HeapAlloc")) {
        *out = x86_guest_alloc(ctx, args[2], (args[1] & 0x8u) != 0 /*HEAP_ZERO_MEMORY*/);
        return 1;
    }
    if (sym_eq(symbol, "HeapReAlloc")) {
        *out = x86_guest_realloc(ctx, args[2], args[3], (args[1] & 0x8u) != 0);
        return 1;
    }
    if (sym_eq(symbol, "HeapFree")) { *out = (uint32_t)x86_guest_free(ctx, args[2]); return 1; }
    if (sym_eq(symbol, "HeapSize")) { *out = x86_guest_blocksize(ctx, args[2]); return 1; }
    if (sym_eq(symbol, "LocalAlloc") || sym_eq(symbol, "GlobalAlloc")) {
        *out = x86_guest_alloc(ctx, args[1], (args[0] & 0x40u) != 0 /*LMEM_ZEROINIT*/);
        return 1;
    }
    if (sym_eq(symbol, "LocalFree") || sym_eq(symbol, "GlobalFree")) {
        x86_guest_free(ctx, args[0]);
        *out = 0;
        return 1;
    }
    if (sym_eq(symbol, "VirtualAlloc")) {
        const uint32_t addr = args[0];
        const uint32_t size = args[1];
        if (!size) { *out = 0; return 1; }
        if (addr) {
            // Honour a caller-chosen address INSIDE the reservation; anything
            // outside it cannot be handed back to a 32-bit guest safely.
            if (addr >= 0x10000u && addr + size > addr &&
                x86_mem_commit(ctx, addr, size) == 0) {
                *out = addr;
            } else {
                char line[160];
                snprintf(line, sizeof(line),
                         "x86: VirtualAlloc(0x%08X, %u) refused (outside the "
                         "guest arena)", addr, size);
                if (ctx->log) ctx->log(line);
                *out = 0;
            }
            return 1;
        }
        *out = x86_guest_alloc(ctx, size, 1);
        return 1;
    }
    if (sym_eq(symbol, "VirtualFree")) {
        if (args[2] & 0x8000u /*MEM_RELEASE*/) x86_guest_free(ctx, args[0]);
        *out = 1;
        return 1;
    }
    if (sym_eq(symbol, "VirtualQuery")) {
        // 32-bit MEMORY_BASIC_INFORMATION is 28 bytes.
        const uint32_t addr = args[0];
        const uint32_t mbi = args[1];
        const uint32_t len = args[2];
        if (!mbi || len < 28u) { *out = 0; return 1; }
        // Zero the struct first.
        for (int i = 0; i < 28; i++) x86_mem_write8(ctx, mbi + i, 0);
        const uint32_t page = addr & ~0xFFFu;
        // Report the page as committed (MEM_COMMIT) with PAGE_READWRITE.
        x86_mem_write32(ctx, mbi + 0, page);     // BaseAddress
        x86_mem_write32(ctx, mbi + 4, page);     // AllocationBase
        x86_mem_write32(ctx, mbi + 8, 0x04u);    // AllocationProtect (PAGE_READWRITE)
        x86_mem_write32(ctx, mbi + 12, 0x1000u); // RegionSize
        x86_mem_write32(ctx, mbi + 16, 0x1000u); // State (MEM_COMMIT)
        x86_mem_write32(ctx, mbi + 20, 0x04u);   // Protect
        x86_mem_write32(ctx, mbi + 24, 0x20000u);// Type (MEM_PRIVATE)
        *out = 28u;
        return 1;
    }
    if (sym_eq(symbol, "VirtualProtect")) {
        const uint32_t addr = args[0];
        const uint32_t size = args[1];
        // Honour the request inside the reservation; report success.
        if (size && x86_mem_commit(ctx, addr, size) == 0) {
            if (args[3]) x86_mem_write32(ctx, args[3], 0x04u); // old protect
            *out = 1;
        } else {
            *out = 0;
        }
        return 1;
    }
    if (sym_eq(symbol, "GetStartupInfoA") || sym_eq(symbol, "GetStartupInfoW")) {
        // 32-bit STARTUPINFO has seven pointer/handle fields that would
        // otherwise cause the Win64 bridge to overwrite the caller's stack.
        const uint32_t info = args[0];
        constexpr uint32_t size = 68;
        if (info && info <= UINT32_MAX - (size - 1)) {
            x86_mem_write32(ctx, info, size);
            for (uint32_t offset = 4; offset < size; offset += 4)
                x86_mem_write32(ctx, info + offset, 0);
        }
        *out = 0;
        return 1;
    }
    if (sym_eq(symbol, "GetSystemInfo") || sym_eq(symbol, "GetNativeSystemInfo")) {
        const uint32_t si = args[0];
        if (!si) { *out = 0; return 1; }
        // 32-bit SYSTEM_INFO is 36 bytes.
        for (int i = 0; i < 36; i++) x86_mem_write8(ctx, si + i, 0);
        x86_mem_write16(ctx, si + 0, 0);        // wProcessorArchitecture (0 = x86)
        x86_mem_write16(ctx, si + 2, 0);        // wReserved
        x86_mem_write32(ctx, si + 4, 4096);     // dwPageSize
        x86_mem_write32(ctx, si + 8, 0x10000);  // lpMinimumApplicationAddress
        x86_mem_write32(ctx, si + 12, 0x7FFEFFFF); // lpMaximumApplicationAddress
        x86_mem_write32(ctx, si + 16, 0xFF);     // dwActiveProcessorMask
        x86_mem_write32(ctx, si + 20, 8);       // dwNumberOfProcessors
        x86_mem_write32(ctx, si + 24, 586);      // dwProcessorType (PROCESSOR_INTEL_PENTIUM)
        x86_mem_write32(ctx, si + 28, 0x10000); // dwAllocationGranularity
        x86_mem_write16(ctx, si + 32, 6);       // wProcessorLevel
        x86_mem_write16(ctx, si + 34, 0);       // wProcessorRevision
        *out = 0;
        return 1;
    }
    const bool legacy_heap = x86_ansi_crt(module) && !mod_eq(module, "msvcrt") && !mod_eq(module, "ucrtbase");
    if (mod_eq(module, "msvcrt") || mod_eq(module, "ucrtbase") || legacy_heap) {
        if (sym_eq(symbol, "malloc") || (legacy_heap && sym_eq(symbol, "_malloc_crt"))) { *out = x86_guest_alloc(ctx, args[0], 0); return 1; }
        if (sym_eq(symbol, "calloc")) {
            const uint32_t total = args[0] * args[1];
            if (args[0] && args[1] && total / args[1] != args[0]) { *out = 0; return 1; }
            *out = x86_guest_alloc(ctx, total, 1);
            return 1;
        }
        if (sym_eq(symbol, "realloc")) { *out = x86_guest_realloc(ctx, args[0], args[1], 0); return 1; }
        if (sym_eq(symbol, "free") || sym_eq(symbol, "_free")) {
            x86_guest_free(ctx, args[0]);
            *out = 0;
            return 1;
        }
        if (sym_eq(symbol, "_msize")) { *out = x86_guest_blocksize(ctx, args[0]); return 1; }
    }
    return 0;
}

struct x86_crt_state {
    uint8_t* mem_tag = nullptr;
    std::mutex gl_strings_mutex;
    std::unordered_map<const char*, u32> gl_strings;
    std::mutex vc10_exception_guard;
    u32 vc10_exception_vtable = 0;
    u32 mfc_mgr_va = 0;  // R15: guest IAtlStringMgr block
    u32 mfc_nil_va = 0;  // R15: guest nil CStringData chars
    uint32_t cur_exc_va = 0;
    uint32_t argc_va = 0;
    uint32_t argv_va = 0;
    uint32_t wargv_va = 0;
    uint32_t env_va = 0;
    uint32_t wenv_va = 0;
    uint32_t cmd_a_va = 0;
    uint32_t cmd_w_va = 0;
    uint32_t lc_cp_va = 0;
    uint32_t fmode_va = 0;
    uint32_t commode_va = 0;
    uint32_t acmdln_va = 0;
    uint32_t fpu_cw = 0x0009001Fu;
    int new_mode = 0;
    std::recursive_mutex crt_locks[64];
    struct serial_loop { u32 first=0,last=0; bool ready=false; u32 depth=0; };
    std::mutex omp_guard;
    std::unordered_map<u32,serial_loop> omp_loops;
    std::recursive_mutex omp_locks[64];
    std::unordered_map<std::thread::id,std::unordered_map<u32,u32>> omp_owned;
    std::mutex tokens_guard;
    std::unordered_map<u32,u32> wcs_tokens;
    std::mutex mtx_tbl_guard;
    std::unordered_map<uint32_t, std::shared_ptr<std::recursive_mutex>> guest_mtx;
    // Run 376: msvcp90 basic_ostringstream/ios state keyed by guest `this`.
    struct msvcp90_ios { std::string buf; int32_t width = 0;
                         int32_t flags = 0x201; int32_t state = 0;
                         // Run 377: msvcp100 streambuf areas.
                         uint32_t sb_va = 0;
                         uint32_t gfirst = 0, gn = 0, glast = 0;
                         uint32_t pfirst = 0, pn = 0, plast = 0; };
    std::unordered_map<uint32_t, msvcp90_ios> msvcp90_oss;
    trt_msvcp_cnd_table guest_msvcp_cnd;
    // CONCRT140 sync objects, keyed by the guest `this` pointer. The
    // critical_section tracks its recursion depth so _Condition_variable
    // waits can release it fully (the OS SleepConditionVariableCS does the
    // same); the x86 lane runs each guest thread on a host thread, so host
    // primitives are the faithful backing.
    struct concrt_cs {
        std::recursive_mutex m;
        int depth = 0;
    };
    std::unordered_map<uint32_t, std::shared_ptr<concrt_cs>> guest_cs;
    std::unordered_map<uint32_t, std::shared_ptr<std::condition_variable_any>>
        guest_cnd;
    // Run 423: vccorlib110 (WinRT C++/CX) side tables. Guest pointers and
    // guest-width values only -- the ref-class field layout is not modelled.
    std::mutex vccorlib_guard;
    struct vccorlib_source {
        std::vector<uint32_t> targets;
        std::vector<uint64_t> tokens;
    };
    std::unordered_map<uint32_t, vccorlib_source> vccorlib_events;
    std::unordered_map<uint32_t, uint32_t> vccorlib_instances;   // guest this -> ctor kind
    std::unordered_map<uint32_t, uint32_t> vccorlib_exceptions;  // guest record -> HRESULT
    uint32_t vccorlib_target_array_va = 0;  // guest copy of a target list
    uint32_t vccorlib_target_array_cap = 0;
    uint64_t vccorlib_next_token = 0;
    uint32_t se_translator = 0;
    // Wine-port (msvcr80/100/120 file IO): per-context fd table + guest cells.
    // Small int fd -> host fd (from _open) / host FILE* (from _fdopen).
    std::mutex crt_files_mutex;
    std::unordered_map<int, int> crt_host_fd;
    std::unordered_map<int, FILE*> crt_host_stream;
    std::unordered_map<int, i32> crt_textmode;  // fd -> _O_TEXT(0x4000)/_O_BINARY
    int crt_next_fd = 3;
    uint32_t timezone_va = 0;
    uint32_t daylight_va = 0;
    uint32_t tm_va = 0;
    uint32_t tzname_va = 0;
    uint32_t errno_va = 0;
    uint32_t sys_nerr_va = 0;
    uint32_t iob_va = 0;
    uint32_t locale_va = 0;
    // Wine-port module 2 (msvcp140 PE32 synthesized vtables/vbtables & traps)
    uint32_t msvcp_vtable_sb = 0;
    uint32_t msvcp_vtable_ios = 0;
    uint32_t msvcp_vtable_istream = 0;
    uint32_t msvcp_vtable_ostream = 0;
    uint32_t msvcp_vtable_iostream = 0;
    uint32_t msvcp_vbtable_istream = 0;
    uint32_t msvcp_vbtable_ostream = 0;
    uint32_t msvcp_vbtable_iostream1 = 0;
    uint32_t msvcp_vbtable_iostream2 = 0;
    uint32_t msvcp_sb_traps[15] = {0};
    uint32_t msvcp_setprec_trap = 0;
    uint32_t msvcp140_numpunct_char_id_va = 0;
    // Run 422: msvcp80/90/100 string::npos data import (GHWT_Definitive).
    // One 4-byte guest cell holding 0xFFFFFFFF serves both element types;
    // the import patch writes its address into the guest IAT.
    uint32_t msvcp_npos_va = 0;
    uint32_t msvcp140_ctype_wchar_facet_va = 0;
    uint32_t msvcp140_locimp_va = 0;

    // Wine-port module 3 (msvcp120 PE32 synthesized vtables & DATA exports)
    uint32_t msvcp120_vtable_locimp = 0;
    uint32_t msvcp120_vtable_codecvt_base = 0;
    uint32_t msvcp120_vtable_codecvt_wchar = 0;
    uint32_t msvcp120_vtable_cout_sb = 0;
    uint32_t msvcp120_vtable_cerr_sb = 0;
    uint32_t msvcp120_cout_sb_va = 0;
    uint32_t msvcp120_cerr_sb_va = 0;
    uint32_t msvcp120_cout_va = 0;
    uint32_t msvcp120_cerr_va = 0;
    uint32_t msvcp120_codecvt_wchar_id_va = 0;
    uint32_t msvcp120_finf_va = 0;
    uint32_t msvcp120_fnan_va = 0;
    uint32_t msvcp120_inf_va = 0;
    uint32_t msvcp120_nan_va = 0;

    std::vector<uint32_t> atexit_fns;

    ~x86_crt_state() {
        for (const auto& [fd, host_fd] : crt_host_fd) {
            if (fd < 3) continue;
            const auto stream = crt_host_stream.find(fd);
            trt_crt_close_host(stream == crt_host_stream.end() ? nullptr : stream->second,
                               host_fd, nullptr);
        }
    }
};

static std::mutex g_x86_crt_states_mtx;
static std::unordered_map<const void*, std::unique_ptr<x86_crt_state>> g_x86_crt_states;

static x86_crt_state& x86_crt_for(x86_context* ctx) {
    const void* key = ctx->mem.base ? static_cast<const void*>(ctx->mem.base)
                                    : static_cast<const void*>(ctx);
    std::lock_guard<std::mutex> lk(g_x86_crt_states_mtx);
    auto& ptr = g_x86_crt_states[key];
    if (!ptr || ptr->mem_tag != ctx->mem.base) {
        ptr = std::make_unique<x86_crt_state>();
        ptr->mem_tag = ctx->mem.base;
    }
    return *ptr;
}

// These GL/WGL queries return immutable bridge strings. Keep one guest copy
// for the arena's lifetime, including when several guest threads query it.
static u32 x86_static_gl_string(x86_context* ctx, const char* text) {
    if (!text || !ctx->mem.base) return 0;
    auto& state = x86_crt_for(ctx);
    std::lock_guard lock(state.gl_strings_mutex);
    const auto cached = state.gl_strings.find(text);
    if (cached != state.gl_strings.end()) return cached->second;
    const u32 bytes = static_cast<u32>(strlen(text) + 1);
    const u32 guest = x86_guest_alloc(ctx, bytes, 0);
    if (!guest) return 0;
    memcpy(ctx->mem.base + guest, text, bytes);
    state.gl_strings.emplace(text, guest);
    return guest;
}

void x86_crt_reset(x86_context* ctx) {
    if (!ctx) return;
    std::lock_guard<std::mutex> lk(g_x86_crt_states_mtx);
    if (ctx->mem.base) g_x86_crt_states.erase(static_cast<const void*>(ctx->mem.base));
    g_x86_crt_states.erase(static_cast<const void*>(ctx));
}

static void x86_crt_ensure_argv(x86_context* ctx, x86_crt_state& st) {
    if (st.argc_va || !ctx->mem.base) return;
    const char* raw_cmd = trt_GetCommandLineA();
    std::string cmd = raw_cmd ? raw_cmd : "guest.exe";
    std::vector<std::string> args;
    size_t i = 0;
    while (i < cmd.size()) {
        while (i < cmd.size() && (cmd[i] == ' ' || cmd[i] == '\t')) ++i;
        if (i >= cmd.size()) break;
        std::string cur;
        bool in_q = false;
        while (i < cmd.size()) {
            char ch = cmd[i++];
            if (ch == '"') { in_q = !in_q; continue; }
            if (!in_q && (ch == ' ' || ch == '\t')) break;
            cur.push_back(ch);
        }
        args.push_back(std::move(cur));
    }
    if (args.empty()) args.push_back("guest.exe");

    st.cmd_a_va = x86_guest_alloc(ctx, (uint32_t)cmd.size() + 1u, 1);
    if (st.cmd_a_va) memcpy(ctx->mem.base + st.cmd_a_va, cmd.c_str(), cmd.size() + 1u);
    st.cmd_w_va = x86_guest_alloc(ctx, ((uint32_t)cmd.size() + 1u) * 2u, 1);
    if (st.cmd_w_va) {
        for (size_t k = 0; k <= cmd.size(); ++k)
            x86_mem_write16(ctx, st.cmd_w_va + (uint32_t)(k * 2u), (uint8_t)cmd[k]);
    }

    st.argc_va = x86_guest_alloc(ctx, 4u, 1);
    if (st.argc_va) x86_mem_write32(ctx, st.argc_va, (uint32_t)args.size());

    st.argv_va = x86_guest_alloc(ctx, ((uint32_t)args.size() + 1u) * 4u, 1);
    st.wargv_va = x86_guest_alloc(ctx, ((uint32_t)args.size() + 1u) * 4u, 1);
    for (size_t k = 0; k < args.size(); ++k) {
        uint32_t sa = x86_guest_alloc(ctx, (uint32_t)args[k].size() + 1u, 1);
        if (sa) memcpy(ctx->mem.base + sa, args[k].c_str(), args[k].size() + 1u);
        if (st.argv_va) x86_mem_write32(ctx, st.argv_va + (uint32_t)k * 4u, sa);

        uint32_t sw = x86_guest_alloc(ctx, ((uint32_t)args[k].size() + 1u) * 2u, 1);
        if (sw) {
            for (size_t j = 0; j <= args[k].size(); ++j)
                x86_mem_write16(ctx, sw + (uint32_t)(j * 2u), (uint8_t)args[k][j]);
        }
        if (st.wargv_va) x86_mem_write32(ctx, st.wargv_va + (uint32_t)k * 4u, sw);
    }

    static const char* const kEnv[] = {"PATH=C:\\Windows\\System32", "SYSTEMROOT=C:\\Windows", nullptr};
    st.env_va = x86_guest_alloc(ctx, 3u * 4u, 1);
    st.wenv_va = x86_guest_alloc(ctx, 3u * 4u, 1);
    for (int k = 0; k < 2; ++k) {
        size_t l = strlen(kEnv[k]);
        uint32_t ea = x86_guest_alloc(ctx, (uint32_t)l + 1u, 1);
        if (ea) memcpy(ctx->mem.base + ea, kEnv[k], l + 1u);
        if (st.env_va) x86_mem_write32(ctx, st.env_va + (uint32_t)k * 4u, ea);
        uint32_t ew = x86_guest_alloc(ctx, ((uint32_t)l + 1u) * 2u, 1);
        if (ew) {
            for (size_t j = 0; j <= l; ++j)
                x86_mem_write16(ctx, ew + (uint32_t)(j * 2u), (uint8_t)kEnv[k][j]);
        }
        if (st.wenv_va) x86_mem_write32(ctx, st.wenv_va + (uint32_t)k * 4u, ew);
    }
    st.lc_cp_va = x86_guest_alloc(ctx, 4u, 1);
    if (st.lc_cp_va) x86_mem_write32(ctx, st.lc_cp_va, 65001u);
}

static bool x86_handle_ci_math(x86_context* ctx, const char* symbol, uint32_t* out) {
    const auto* helper = trt_pe32_find_ci(symbol);
    if (!helper) return false;
    unsigned top = ctx->regs.fpu_top & 7u;
    if (helper->binary) {
        const double right = ctx->regs.fpu[top];
        ctx->regs.fpu_tags[top] = 3;
        top = (top + 1) & 7u;
        ctx->regs.fpu_top = top;
        ctx->regs.fpu[top] = helper->binary(ctx->regs.fpu[top], right);
    } else {
        ctx->regs.fpu[top] = helper->unary(ctx->regs.fpu[top]);
    }
    ctx->regs.fpu_tags[top] = 0;
    *out = 0;
    return true;
}

// Wine dlls/msvcrt/math.c (__libm_sse2_*, @ 42c95e676ec8);
// api-ms-win-crt-math-l1-1-0.dll forwards to ucrtbase/msvcrt in Wine/Windows.
// Non-precise __libm_sse2_* and *_precise variants both route to the same host
// libm via XMM0/XMM1 (strict precise semantics are a superset of non-precise
// correctness). POSIX dependency: host libm (<cmath>) -> engine host <cmath>.
static bool x86_handle_libm_sse2(x86_context* ctx, const char* symbol, uint32_t* out) {
    if (!symbol) return false;
    const char* op = nullptr;
    if (strncmp(symbol, "__libm_sse2_", 12) == 0) op = symbol + 12;
    else if (strncmp(symbol, "_libm_sse2_", 11) == 0) op = symbol + 11;
    else return false;
    char base[32];
    size_t blen = strlen(op);
    if (blen >= sizeof(base)) return false;
    memcpy(base, op, blen + 1);
    if (blen > 8 && strcmp(base + blen - 8, "_precise") == 0) base[blen - 8] = 0;

    struct sse1_ent { const char* name; double (*fn)(double); };
    static const sse1_ent k_sse1[] = {
        {"sqrt", ::sqrt}, {"sin", ::sin}, {"cos", ::cos}, {"tan", ::tan},
        {"asin", ::asin}, {"acos", ::acos}, {"atan", ::atan},
        {"exp", ::exp}, {"log", ::log}, {"log10", ::log10},
    };
    for (const auto& e : k_sse1) {
        if (strcmp(base, e.name) == 0) {
            double x = 0.0;
            memcpy(&x, ctx->regs.xmm[0], 8);
            double r = e.fn(x);
            memcpy(ctx->regs.xmm[0], &r, 8);
            *out = 0;
            return true;
        }
        char fname[32];
        snprintf(fname, sizeof(fname), "%sf", e.name);
        if (strcmp(base, fname) == 0) {
            float x = 0.0f;
            memcpy(&x, ctx->regs.xmm[0], 4);
            float r = (float)e.fn((double)x);
            memcpy(ctx->regs.xmm[0], &r, 4);
            *out = 0;
            return true;
        }
    }
    struct sse2_ent { const char* name; double (*fn)(double, double); };
    static const sse2_ent k_sse2[] = {
        {"pow", ::pow}, {"atan2", ::atan2}, {"fmod", ::fmod},
    };
    for (const auto& e : k_sse2) {
        if (strcmp(base, e.name) == 0) {
            double a = 0.0, b = 0.0;
            memcpy(&a, ctx->regs.xmm[0], 8);
            memcpy(&b, ctx->regs.xmm[1], 8);
            double r = e.fn(a, b);
            memcpy(ctx->regs.xmm[0], &r, 8);
            *out = 0;
            return true;
        }
        char fname[32];
        snprintf(fname, sizeof(fname), "%sf", e.name);
        if (strcmp(base, fname) == 0) {
            float a = 0.0f, b = 0.0f;
            memcpy(&a, ctx->regs.xmm[0], 4);
            memcpy(&b, ctx->regs.xmm[1], 4);
            float r = (float)e.fn((double)a, (double)b);
            memcpy(ctx->regs.xmm[0], &r, 4);
            *out = 0;
            return true;
        }
    }
    return false;
}

static uint32_t x86_guest_rtti_cast(x86_context* ctx, uint32_t inptr,
                                    int32_t vf_delta, uint32_t target_type) {
    if (!inptr || !ctx->mem.base) return 0;
    uint32_t vptr_obj = (vf_delta != 0 && x86_span_mapped(ctx, (uint32_t)((int32_t)inptr - vf_delta), 4))
                        ? (uint32_t)((int32_t)inptr - vf_delta) : inptr;
    if (!x86_span_mapped(ctx, vptr_obj, 4)) return 0;
    uint32_t vft = x86_mem_read32(ctx, vptr_obj);
    if (!vft || vft < 4 || !x86_span_mapped(ctx, vft - 4, 4)) return 0;
    uint32_t col = x86_mem_read32(ctx, vft - 4);
    if (!col || !x86_span_mapped(ctx, col, 20)) return 0;
    if (x86_mem_read32(ctx, col) != 0) return 0; // x86 COL signature == 0
    uint32_t offset = x86_mem_read32(ctx, col + 4);
    uint32_t complete_obj = inptr - offset;
    uint32_t chd = x86_mem_read32(ctx, col + 16);
    if (!chd || !x86_span_mapped(ctx, chd, 16)) return 0;
    uint32_t num_bases = x86_mem_read32(ctx, chd + 8);
    uint32_t base_arr = x86_mem_read32(ctx, chd + 12);
    if (num_bases > 128 || !base_arr || !x86_span_mapped(ctx, base_arr, num_bases * 4))
        return 0;
    char want_name[256] = {0};
    if (target_type && x86_span_mapped(ctx, target_type + 8, 1))
        x86_read_cstr(ctx, target_type + 8, want_name, sizeof(want_name));
    for (uint32_t i = 0; i < num_bases; ++i) {
        uint32_t bc = x86_mem_read32(ctx, base_arr + i * 4);
        if (!bc || !x86_span_mapped(ctx, bc, 16)) continue;
        uint32_t td = x86_mem_read32(ctx, bc);
        bool match = (td == target_type);
        if (!match && td && want_name[0] && x86_span_mapped(ctx, td + 8, 1)) {
            char cur_name[256] = {0};
            x86_read_cstr(ctx, td + 8, cur_name, sizeof(cur_name));
            match = (strcmp(cur_name, want_name) == 0);
        }
        if (match) {
            int32_t mdisp = (int32_t)x86_mem_read32(ctx, bc + 8);
            return (uint32_t)((int32_t)complete_obj + mdisp);
        }
    }
    return 0;
}

static void x86_raise_guest_or_halt(x86_context* ctx, uint32_t code, uint32_t flags,
                                    uint32_t nparams, const uint32_t* params,
                                    const char* why) {
    uint32_t ret_eip = ctx->regs.esp ? x86_mem_read32(ctx, ctx->regs.esp) : ctx->regs.eip;
    if (x86_raise_seh(ctx, code, flags, ret_eip, nparams, params) == 0) {
        return; // Guest SEH handled cleanly (may have mutated EIP/ESP).
    }
    char msg[192];
    snprintf(msg, sizeof(msg), "x86: unhandled guest %s 0x%08X at 0x%08X",
             why, code, ret_eip);
    if (ctx->log) ctx->log(msg);
    ctx->execution = X86_EXEC_GUEST_ERROR;
    ctx->running = 0;
}

// Scan without letting a host string routine cross the guest reservation or
// commit memory on behalf of a malformed string argument.
static bool x86_ansi_string_end(x86_context* ctx, u32 start, u64* end) {
    constexpr u64 arena_end = 1ull << 32;
    *end = start;
    if (!ctx->mem.base || !start) return false;
    for (; *end < arena_end;) {
        const u32 address = (u32)*end;
        if (!x86_page_mapped(ctx, address >> X86_PAGE_SHIFT)) return false;
        const size_t length = X86_PAGE_SIZE - (address & (X86_PAGE_SIZE - 1));
        const u8* page = ctx->mem.base + address;
        const auto* nul = static_cast<const u8*>(memchr(page, 0, length));
        if (nul) {
            *end += (size_t)(nul - page);
            return true;
        }
        *end += length;
    }
    return false;
}

static bool x86_wide_string_end(x86_context* ctx, u32 start, u64* end) {
    constexpr u64 arena_end = 1ull << 32;
    *end = start;
    if (!ctx->mem.base || !start) return false;
    for (; *end + 2 <= arena_end; *end += 2) {
        const u32 addr0 = (u32)*end;
        const u32 addr1 = (u32)(*end + 1);
        if (!x86_page_mapped(ctx, addr0 >> X86_PAGE_SHIFT) ||
            !x86_page_mapped(ctx, addr1 >> X86_PAGE_SHIFT)) {
            return false;
        }
        const u16 ch = (u16)ctx->mem.base[addr0] | ((u16)ctx->mem.base[addr1] << 8);
        if (ch == 0) return true;
    }
    return false;
}

static bool x86_range_mapped(x86_context* ctx, u64 start, u64 count, u64* bad_addr = nullptr) {
    if (count == 0) return true;
    constexpr u64 arena_end = 1ull << 32;
    if (!ctx->mem.base || !start || start + count > arena_end) {
        if (bad_addr) *bad_addr = start ? arena_end : 0;
        return false;
    }
    for (u64 page = start; page < start + count; page = (page | (X86_PAGE_SIZE - 1)) + 1) {
        if (!x86_page_mapped(ctx, (u32)page >> X86_PAGE_SHIFT)) {
            if (bad_addr) *bad_addr = page;
            return false;
        }
    }
    return true;
}

static void x86_note_code_range(x86_context* ctx, u64 start, u64 count) {
    if (count == 0) return;
    for (u64 page = start; page < start + count; page = (page | (X86_PAGE_SIZE - 1)) + 1)
        x86_note_code_write(ctx, (u32)page);
}

// Keep PE32 string, path, and memory routines inside validated guest memory so
// invalid/unmapped guest pointers never host-fault inside native strlen/memcpy
// and pointer-returning functions always return 32-bit guest VAs rather than
// truncated 64-bit host pointers (Half-Life hl.exe / GoldSrc host_fault).
static bool x86_guest_string_copy(x86_context* ctx, const char* module, const char* symbol,
                                 const uint32_t* args, uint32_t* out) {
    if (!symbol) return false;
    constexpr u64 arena_end = 1ull << 32;

    if (x86_kernel_module(module)) {
        if (sym_eq(symbol, "lstrlenA")) {
            u64 end = 0;
            *out = (args[0] && x86_ansi_string_end(ctx, args[0], &end)) ? (u32)(end - args[0]) : 0;
            return true;
        }
        if (sym_eq(symbol, "lstrlenW")) {
            u64 end = 0;
            *out = (args[0] && x86_wide_string_end(ctx, args[0], &end)) ? (u32)((end - args[0]) / 2) : 0;
            return true;
        }
        if (sym_eq(symbol, "lstrcpyA") || sym_eq(symbol, "lstrcatA")) {
            const bool append = sym_eq(symbol, "lstrcatA");
            u64 dest = args[0];
            if (append && !x86_ansi_string_end(ctx, args[0], &dest)) { *out = 0; return true; }
            u64 source_end = 0;
            if (!x86_ansi_string_end(ctx, args[1], &source_end)) { *out = 0; return true; }
            const u64 count = source_end - args[1] + 1;
            if (!x86_range_mapped(ctx, dest, count)) { *out = 0; return true; }
            memmove(ctx->mem.base + dest, ctx->mem.base + args[1], (size_t)count);
            x86_note_code_range(ctx, dest, count);
            *out = args[0];
            return true;
        }
        if (sym_eq(symbol, "lstrcpyW") || sym_eq(symbol, "lstrcatW")) {
            const bool append = sym_eq(symbol, "lstrcatW");
            u64 dest = args[0];
            if (append && !x86_wide_string_end(ctx, args[0], &dest)) { *out = 0; return true; }
            u64 source_end = 0;
            if (!x86_wide_string_end(ctx, args[1], &source_end)) { *out = 0; return true; }
            const u64 count = source_end - args[1] + 2;
            if (!x86_range_mapped(ctx, dest, count)) { *out = 0; return true; }
            memmove(ctx->mem.base + dest, ctx->mem.base + args[1], (size_t)count);
            x86_note_code_range(ctx, dest, count);
            *out = args[0];
            return true;
        }
        if (sym_eq(symbol, "lstrcpynA")) {
            const u32 dst = args[0], src = args[1];
            const int cch = (int)args[2];
            if (!dst || !src) { *out = 0; return true; }
            if (cch <= 0) { *out = dst; return true; }
            const u64 max_copy = (u64)(cch - 1);
            u64 copy_len = 0;
            for (; copy_len < max_copy; ++copy_len) {
                const u64 at = (u64)src + copy_len;
                if (at >= arena_end || !x86_page_mapped(ctx, (u32)at >> X86_PAGE_SHIFT)) {
                    *out = 0; return true;
                }
                if (ctx->mem.base[at] == 0) break;
            }
            if (!x86_range_mapped(ctx, dst, copy_len + 1)) { *out = 0; return true; }
            if (copy_len) memmove(ctx->mem.base + dst, ctx->mem.base + src, (size_t)copy_len);
            ctx->mem.base[(u64)dst + copy_len] = 0;
            x86_note_code_range(ctx, dst, copy_len + 1);
            *out = dst;
            return true;
        }
        if (sym_eq(symbol, "lstrcpynW")) {
            const u32 dst = args[0], src = args[1];
            const int cch = (int)args[2];
            if (!dst || !src) { *out = 0; return true; }
            if (cch <= 0) { *out = dst; return true; }
            const u64 max_chars = (u64)(cch - 1);
            u64 copy_chars = 0;
            for (; copy_chars < max_chars; ++copy_chars) {
                const u64 at = (u64)src + copy_chars * 2;
                if (at + 2 > arena_end ||
                    !x86_page_mapped(ctx, (u32)at >> X86_PAGE_SHIFT) ||
                    !x86_page_mapped(ctx, (u32)(at + 1) >> X86_PAGE_SHIFT)) {
                    *out = 0; return true;
                }
                if (ctx->mem.base[at] == 0 && ctx->mem.base[at + 1] == 0) break;
            }
            const u64 bytes = copy_chars * 2;
            if (!x86_range_mapped(ctx, dst, bytes + 2)) { *out = 0; return true; }
            if (bytes) memmove(ctx->mem.base + dst, ctx->mem.base + src, (size_t)bytes);
            ctx->mem.base[(u64)dst + bytes] = 0;
            ctx->mem.base[(u64)dst + bytes + 1] = 0;
            x86_note_code_range(ctx, dst, bytes + 2);
            *out = dst;
            return true;
        }
        if (sym_eq(symbol, "GetLongPathNameA") || sym_eq(symbol, "GetShortPathNameA")) {
            u64 src_end = 0;
            if (!args[0] || !x86_ansi_string_end(ctx, args[0], &src_end)) {
                ctx->last_error = 87;
                *out = 0;
                return true;
            }
            const u32 n = (u32)(src_end - args[0]);
            if (!args[1] || args[2] <= n) {
                *out = n + 1;
                return true;
            }
            if (!x86_range_mapped(ctx, args[1], (u64)n + 1)) {
                ctx->last_error = 87;
                *out = 0;
                return true;
            }
            memmove(ctx->mem.base + args[1], ctx->mem.base + args[0], (size_t)n + 1);
            x86_note_code_range(ctx, args[1], (u64)n + 1);
            *out = n;
            return true;
        }
        if (sym_eq(symbol, "GetLongPathNameW") || sym_eq(symbol, "GetShortPathNameW")) {
            u64 src_end = 0;
            if (!args[0] || !x86_wide_string_end(ctx, args[0], &src_end)) {
                ctx->last_error = 87;
                *out = 0;
                return true;
            }
            const u32 n = (u32)((src_end - args[0]) / 2);
            if (!args[1] || args[2] <= n) {
                *out = n + 1;
                return true;
            }
            const u64 bytes = ((u64)n + 1) * 2;
            if (!x86_range_mapped(ctx, args[1], bytes)) {
                ctx->last_error = 87;
                *out = 0;
                return true;
            }
            memmove(ctx->mem.base + args[1], ctx->mem.base + args[0], (size_t)bytes);
            x86_note_code_range(ctx, args[1], bytes);
            *out = n;
            return true;
        }
        if (sym_eq(symbol, "IsBadReadPtr") || sym_eq(symbol, "IsBadWritePtr")) {
            if (args[1] == 0) { *out = 0; return true; }
            *out = x86_range_mapped(ctx, args[0], args[1]) ? 0u : 1u;
            return true;
        }
        if (sym_eq(symbol, "IsBadCodePtr")) {
            *out = (args[0] && x86_range_mapped(ctx, args[0], 1)) ? 0u : 1u;
            return true;
        }
        if (sym_eq(symbol, "IsBadStringPtrA")) {
            const u32 s = args[0], maxc = args[1];
            if (maxc == 0) { *out = 0; return true; }
            if (!ctx->mem.base || !s) { *out = 1; return true; }
            for (u64 i = 0; i < maxc; ++i) {
                const u64 at = (u64)s + i;
                if (at >= arena_end || !x86_page_mapped(ctx, (u32)at >> X86_PAGE_SHIFT)) {
                    *out = 1; return true;
                }
                if (ctx->mem.base[at] == 0) break;
            }
            *out = 0;
            return true;
        }
        if (sym_eq(symbol, "IsBadStringPtrW")) {
            const u32 s = args[0], maxc = args[1];
            if (maxc == 0) { *out = 0; return true; }
            if (!ctx->mem.base || !s) { *out = 1; return true; }
            for (u64 i = 0; i < maxc; ++i) {
                const u64 at = (u64)s + i * 2;
                if (at + 2 > arena_end ||
                    !x86_page_mapped(ctx, (u32)at >> X86_PAGE_SHIFT) ||
                    !x86_page_mapped(ctx, (u32)(at + 1) >> X86_PAGE_SHIFT)) {
                    *out = 1; return true;
                }
                if (ctx->mem.base[at] == 0 && ctx->mem.base[at + 1] == 0) break;
            }
            *out = 0;
            return true;
        }
        if (sym_eq(symbol, "lstrcmpA") || sym_eq(symbol, "lstrcmpiA")) {
            const bool ci = sym_eq(symbol, "lstrcmpiA");
            u64 e0 = 0, e1 = 0;
            if (!x86_ansi_string_end(ctx, args[0], &e0) || !x86_ansi_string_end(ctx, args[1], &e1)) {
                *out = 0; return true;
            }
            const u8* p0 = ctx->mem.base + args[0];
            const u8* p1 = ctx->mem.base + args[1];
            auto fold = [&](u8 c) -> u8 { return (ci && c >= 'A' && c <= 'Z') ? (u8)(c + 32) : c; };
            for (size_t i = 0;; ++i) {
                const u8 c0 = fold(p0[i]), c1 = fold(p1[i]);
                if (c0 != c1) { *out = (u32)(c0 < c1 ? -1 : 1); return true; }
                if (c0 == 0) { *out = 0; return true; }
            }
        }
        if (sym_eq(symbol, "lstrcmpW") || sym_eq(symbol, "lstrcmpiW")) {
            const bool ci = sym_eq(symbol, "lstrcmpiW");
            u64 e0 = 0, e1 = 0;
            if (!x86_wide_string_end(ctx, args[0], &e0) || !x86_wide_string_end(ctx, args[1], &e1)) {
                *out = 0; return true;
            }
            auto fold = [&](u16 c) -> u16 { return (ci && c >= 'A' && c <= 'Z') ? (u16)(c + 32) : c; };
            for (u64 i = 0;; ++i) {
                const u64 a0 = (u64)args[0] + i * 2, a1 = (u64)args[1] + i * 2;
                const u16 c0 = fold((u16)ctx->mem.base[a0] | ((u16)ctx->mem.base[a0 + 1] << 8));
                const u16 c1 = fold((u16)ctx->mem.base[a1] | ((u16)ctx->mem.base[a1 + 1] << 8));
                if (c0 != c1) { *out = (u32)(c0 < c1 ? -1 : 1); return true; }
                if (c0 == 0) { *out = 0; return true; }
            }
        }
        return false;
    }

    const bool is_crt = x86_ansi_crt(module) || (module && strncasecmp(module, "vcruntime", 9) == 0);
    if (!is_crt) return false;

    const auto fail = [&](u32 operation, u64 address) {
        *out = 0;
        const u32 params[] = {operation, (u32)address};
        x86_raise_guest_or_halt(ctx, 0xC0000005u, 0, 2, params, symbol);
        return true;
    };

    if (sym_eq(symbol, "strcpy") || sym_eq(symbol, "strcat")) {
        const bool append = sym_eq(symbol, "strcat");
        u64 dest = args[0];
        if (append && !x86_ansi_string_end(ctx, args[0], &dest)) return fail(0, dest);
        u64 source_end = 0;
        if (!x86_ansi_string_end(ctx, args[1], &source_end)) return fail(0, source_end);
        const u64 count = source_end - args[1] + 1;
        u64 bad = 0;
        if (!x86_range_mapped(ctx, dest, count, &bad)) return fail(1, bad);
        memmove(ctx->mem.base + dest, ctx->mem.base + args[1], (size_t)count);
        x86_note_code_range(ctx, dest, count);
        *out = args[0];
        return true;
    }

    // Preserve x86_legacy_extra errno semantics for msvcr100/msvcr120 symbols.
    if (trt_legacy_slots(module, symbol) >= 0) return false;

    if (sym_eq(symbol, "strlen")) {
        u64 end = 0;
        if (!x86_ansi_string_end(ctx, args[0], &end)) return fail(0, end);
        *out = (u32)(end - args[0]);
        return true;
    }
    if (sym_eq(symbol, "wcslen")) {
        u64 end = 0;
        if (!x86_wide_string_end(ctx, args[0], &end)) return fail(0, end);
        *out = (u32)((end - args[0]) / 2);
        return true;
    }
    if (sym_eq(symbol, "strncpy")) {
        const u32 dst = args[0], src = args[1], n = args[2];
        if (n == 0) { *out = dst; return true; }
        u64 copy_len = 0;
        for (; copy_len < n; ++copy_len) {
            const u64 at = (u64)src + copy_len;
            if (!ctx->mem.base || !src || at >= arena_end ||
                !x86_page_mapped(ctx, (u32)at >> X86_PAGE_SHIFT)) {
                return fail(0, src ? at : 0);
            }
            if (ctx->mem.base[at] == 0) break;
        }
        u64 bad = 0;
        if (!x86_range_mapped(ctx, dst, n, &bad)) return fail(1, bad);
        if (copy_len) memmove(ctx->mem.base + dst, ctx->mem.base + src, (size_t)copy_len);
        if (copy_len < n) memset(ctx->mem.base + dst + copy_len, 0, (size_t)(n - copy_len));
        x86_note_code_range(ctx, dst, n);
        *out = dst;
        return true;
    }
    if (sym_eq(symbol, "strncat")) {
        const u32 dst = args[0], src = args[1], n = args[2];
        u64 dest_end = 0;
        if (!x86_ansi_string_end(ctx, dst, &dest_end)) return fail(0, dest_end);
        u64 copy_len = 0;
        for (; copy_len < n; ++copy_len) {
            const u64 at = (u64)src + copy_len;
            if (!ctx->mem.base || !src || at >= arena_end ||
                !x86_page_mapped(ctx, (u32)at >> X86_PAGE_SHIFT)) {
                return fail(0, src ? at : 0);
            }
            if (ctx->mem.base[at] == 0) break;
        }
        u64 bad = 0;
        if (!x86_range_mapped(ctx, dest_end, copy_len + 1, &bad)) return fail(1, bad);
        if (copy_len) memmove(ctx->mem.base + dest_end, ctx->mem.base + src, (size_t)copy_len);
        ctx->mem.base[dest_end + copy_len] = 0;
        x86_note_code_range(ctx, dest_end, copy_len + 1);
        *out = dst;
        return true;
    }
    if (sym_eq(symbol, "strchr") || sym_eq(symbol, "strrchr")) {
        u64 end = 0;
        if (!x86_ansi_string_end(ctx, args[0], &end)) return fail(0, end);
        const u8 needle = (u8)args[1];
        const u8* base = ctx->mem.base + args[0];
        const size_t len = (size_t)(end - args[0]) + 1;
        if (sym_eq(symbol, "strchr")) {
            const auto* hit = static_cast<const u8*>(memchr(base, needle, len));
            *out = hit ? args[0] + (u32)(hit - base) : 0;
        } else {
            u32 found = 0;
            for (size_t i = 0; i < len; ++i)
                if (base[i] == needle) found = args[0] + (u32)i;
            *out = found;
        }
        return true;
    }
    if (sym_eq(symbol, "strstr")) {
        u64 hend = 0, nend = 0;
        if (!x86_ansi_string_end(ctx, args[0], &hend)) return fail(0, hend);
        if (!x86_ansi_string_end(ctx, args[1], &nend)) return fail(0, nend);
        const char* hay = reinterpret_cast<const char*>(ctx->mem.base + args[0]);
        const char* ndl = reinterpret_cast<const char*>(ctx->mem.base + args[1]);
        const char* hit = strstr(hay, ndl);
        *out = hit ? args[0] + (u32)(hit - hay) : 0;
        return true;
    }
    if (sym_eq(symbol, "strpbrk")) {
        u64 send = 0, aend = 0;
        if (!x86_ansi_string_end(ctx, args[0], &send)) return fail(0, send);
        if (!x86_ansi_string_end(ctx, args[1], &aend)) return fail(0, aend);
        const char* s = reinterpret_cast<const char*>(ctx->mem.base + args[0]);
        const char* accept = reinterpret_cast<const char*>(ctx->mem.base + args[1]);
        const char* hit = strpbrk(s, accept);
        *out = hit ? args[0] + (u32)(hit - s) : 0;
        return true;
    }
    if (sym_eq(symbol, "_strdup") || sym_eq(symbol, "strdup")) {
        if (!args[0]) { *out = 0; return true; }
        u64 end = 0;
        if (!x86_ansi_string_end(ctx, args[0], &end)) return fail(0, end);
        const u64 count = end - args[0] + 1;
        if (count > UINT32_MAX) { *out = 0; return true; }
        const u32 va = x86_guest_alloc(ctx, (u32)count, 1);
        if (va) memcpy(ctx->mem.base + va, ctx->mem.base + args[0], (size_t)count);
        *out = va;
        return true;
    }
    if (sym_eq(symbol, "memcpy") || sym_eq(symbol, "memmove")) {
        const u32 dst = args[0], src = args[1], n = args[2];
        if (n == 0) { *out = dst; return true; }
        u64 bad = 0;
        if (!x86_range_mapped(ctx, src, n, &bad)) return fail(0, bad);
        if (!x86_range_mapped(ctx, dst, n, &bad)) return fail(1, bad);
        memmove(ctx->mem.base + dst, ctx->mem.base + src, n);
        x86_note_code_range(ctx, dst, n);
        *out = dst;
        return true;
    }
    if (sym_eq(symbol, "memset")) {
        const u32 dst = args[0], c = args[1], n = args[2];
        if (n == 0) { *out = dst; return true; }
        u64 bad = 0;
        if (!x86_range_mapped(ctx, dst, n, &bad)) return fail(1, bad);
        memset(ctx->mem.base + dst, (int)(c & 0xFFu), n);
        x86_note_code_range(ctx, dst, n);
        *out = dst;
        return true;
    }
    if (sym_eq(symbol, "memchr")) {
        const u32 s = args[0], c = args[1] & 0xFFu, n = args[2];
        if (n == 0) { *out = 0; return true; }
        if (!ctx->mem.base || !s) return fail(0, 0);
        u64 at = s, rem = n;
        while (rem > 0) {
            if (at >= arena_end) return fail(0, arena_end);
            const u32 addr = (u32)at;
            if (!x86_page_mapped(ctx, addr >> X86_PAGE_SHIFT)) return fail(0, at);
            const size_t chunk = (size_t)std::min<u64>(rem, X86_PAGE_SIZE - (addr & (X86_PAGE_SIZE - 1)));
            const u8* page = ctx->mem.base + addr;
            const auto* hit = static_cast<const u8*>(memchr(page, (int)c, chunk));
            if (hit) {
                *out = addr + (u32)(hit - page);
                return true;
            }
            at += chunk;
            rem -= chunk;
        }
        *out = 0;
        return true;
    }
    if (sym_eq(symbol, "memcmp")) {
        const u32 a = args[0], b = args[1], n = args[2];
        if (n == 0) { *out = 0; return true; }
        u64 bad = 0;
        if (!x86_range_mapped(ctx, a, n, &bad)) return fail(0, bad);
        if (!x86_range_mapped(ctx, b, n, &bad)) return fail(0, bad);
        *out = (u32)memcmp(ctx->mem.base + a, ctx->mem.base + b, n);
        return true;
    }
    if (sym_eq(symbol, "wcscpy") || sym_eq(symbol, "wcscat")) {
        const bool append = sym_eq(symbol, "wcscat");
        u64 dest = args[0];
        if (append && !x86_wide_string_end(ctx, args[0], &dest)) return fail(0, dest);
        u64 src_end = 0;
        if (!x86_wide_string_end(ctx, args[1], &src_end)) return fail(0, src_end);
        const u64 count = src_end - args[1] + 2;
        u64 bad = 0;
        if (!x86_range_mapped(ctx, dest, count, &bad)) return fail(1, bad);
        memmove(ctx->mem.base + dest, ctx->mem.base + args[1], (size_t)count);
        x86_note_code_range(ctx, dest, count);
        *out = args[0];
        return true;
    }
    if (sym_eq(symbol, "wcsncpy")) {
        const u32 dst = args[0], src = args[1], n = args[2];
        if (n == 0) { *out = dst; return true; }
        const u64 total_bytes = (u64)n * 2;
        u64 copy_chars = 0;
        for (; copy_chars < n; ++copy_chars) {
            const u64 at = (u64)src + copy_chars * 2;
            if (!ctx->mem.base || !src || at + 2 > arena_end ||
                !x86_page_mapped(ctx, (u32)at >> X86_PAGE_SHIFT) ||
                !x86_page_mapped(ctx, (u32)(at + 1) >> X86_PAGE_SHIFT)) {
                return fail(0, src ? at : 0);
            }
            if (ctx->mem.base[at] == 0 && ctx->mem.base[at + 1] == 0) break;
        }
        u64 bad = 0;
        if (!x86_range_mapped(ctx, dst, total_bytes, &bad)) return fail(1, bad);
        const u64 copy_bytes = copy_chars * 2;
        if (copy_bytes) memmove(ctx->mem.base + dst, ctx->mem.base + src, (size_t)copy_bytes);
        if (copy_bytes < total_bytes)
            memset(ctx->mem.base + dst + copy_bytes, 0, (size_t)(total_bytes - copy_bytes));
        x86_note_code_range(ctx, dst, total_bytes);
        *out = dst;
        return true;
    }
    if (sym_eq(symbol, "wcschr") || sym_eq(symbol, "wcsrchr")) {
        u64 end = 0;
        if (!x86_wide_string_end(ctx, args[0], &end)) return fail(0, end);
        const u16 needle = (u16)(args[1] & 0xFFFFu);
        const u64 count = (end - args[0]) / 2 + 1;
        u32 found = 0;
        for (u64 i = 0; i < count; ++i) {
            const u64 at = (u64)args[0] + i * 2;
            const u16 ch = (u16)ctx->mem.base[at] | ((u16)ctx->mem.base[at + 1] << 8);
            if (ch == needle) {
                found = (u32)at;
                if (sym_eq(symbol, "wcschr")) break;
            }
        }
        *out = found;
        return true;
    }
    if (sym_eq(symbol, "wcsstr")) {
        u64 hend = 0, nend = 0;
        if (!x86_wide_string_end(ctx, args[0], &hend)) return fail(0, hend);
        if (!x86_wide_string_end(ctx, args[1], &nend)) return fail(0, nend);
        const u64 hlen = (hend - args[0]) / 2;
        const u64 nlen = (nend - args[1]) / 2;
        if (nlen == 0) { *out = args[0]; return true; }
        if (nlen > hlen) { *out = 0; return true; }
        for (u64 i = 0; i + nlen <= hlen; ++i) {
            if (memcmp(ctx->mem.base + args[0] + i * 2, ctx->mem.base + args[1], (size_t)(nlen * 2)) == 0) {
                *out = args[0] + (u32)(i * 2);
                return true;
            }
        }
        *out = 0;
        return true;
    }
    if (sym_eq(symbol, "strcmp") || sym_eq(symbol, "_stricmp") || sym_eq(symbol, "stricmp") || sym_eq(symbol, "_strcmpi")) {
        const bool ci = !sym_eq(symbol, "strcmp");
        u64 e0 = 0, e1 = 0;
        if (!x86_ansi_string_end(ctx, args[0], &e0)) return fail(0, e0);
        if (!x86_ansi_string_end(ctx, args[1], &e1)) return fail(0, e1);
        const u8* p0 = ctx->mem.base + args[0];
        const u8* p1 = ctx->mem.base + args[1];
        auto fold = [&](u8 c) -> u8 { return (ci && c >= 'A' && c <= 'Z') ? (u8)(c + 32) : c; };
        for (size_t i = 0;; ++i) {
            const u8 c0 = fold(p0[i]), c1 = fold(p1[i]);
            if (c0 != c1) { *out = (u32)((int)c0 - (int)c1); return true; }
            if (c0 == 0) { *out = 0; return true; }
        }
    }
    if (sym_eq(symbol, "strncmp") || sym_eq(symbol, "_strnicmp") || sym_eq(symbol, "strnicmp")) {
        const bool ci = !sym_eq(symbol, "strncmp");
        const u32 s0 = args[0], s1 = args[1], n = args[2];
        if (n == 0) { *out = 0; return true; }
        auto fold = [&](u8 c) -> u8 { return (ci && c >= 'A' && c <= 'Z') ? (u8)(c + 32) : c; };
        for (u64 i = 0; i < n; ++i) {
            const u64 a0 = (u64)s0 + i, a1 = (u64)s1 + i;
            if (!ctx->mem.base || !s0 || a0 >= arena_end || !x86_page_mapped(ctx, (u32)a0 >> X86_PAGE_SHIFT))
                return fail(0, s0 ? a0 : 0);
            if (!s1 || a1 >= arena_end || !x86_page_mapped(ctx, (u32)a1 >> X86_PAGE_SHIFT))
                return fail(0, s1 ? a1 : 0);
            const u8 c0 = fold(ctx->mem.base[a0]), c1 = fold(ctx->mem.base[a1]);
            if (c0 != c1) { *out = (u32)((int)c0 - (int)c1); return true; }
            if (c0 == 0) { *out = 0; return true; }
        }
        *out = 0;
        return true;
    }
    if (sym_eq(symbol, "wcscmp") || sym_eq(symbol, "_wcsicmp") || sym_eq(symbol, "wcsicmp")) {
        const bool ci = !sym_eq(symbol, "wcscmp");
        u64 e0 = 0, e1 = 0;
        if (!x86_wide_string_end(ctx, args[0], &e0)) return fail(0, e0);
        if (!x86_wide_string_end(ctx, args[1], &e1)) return fail(0, e1);
        auto fold = [&](u16 c) -> u16 { return (ci && c >= 'A' && c <= 'Z') ? (u16)(c + 32) : c; };
        for (u64 i = 0;; ++i) {
            const u64 a0 = (u64)args[0] + i * 2, a1 = (u64)args[1] + i * 2;
            const u16 c0 = fold((u16)ctx->mem.base[a0] | ((u16)ctx->mem.base[a0 + 1] << 8));
            const u16 c1 = fold((u16)ctx->mem.base[a1] | ((u16)ctx->mem.base[a1 + 1] << 8));
            if (c0 != c1) { *out = (u32)((int)c0 - (int)c1); return true; }
            if (c0 == 0) { *out = 0; return true; }
        }
    }
    if (sym_eq(symbol, "wcsncmp") || sym_eq(symbol, "_wcsnicmp") || sym_eq(symbol, "wcsnicmp")) {
        const bool ci = !sym_eq(symbol, "wcsncmp");
        const u32 s0 = args[0], s1 = args[1], n = args[2];
        if (n == 0) { *out = 0; return true; }
        auto fold = [&](u16 c) -> u16 { return (ci && c >= 'A' && c <= 'Z') ? (u16)(c + 32) : c; };
        for (u64 i = 0; i < n; ++i) {
            const u64 a0 = (u64)s0 + i * 2, a1 = (u64)s1 + i * 2;
            if (!ctx->mem.base || !s0 || a0 + 2 > arena_end ||
                !x86_page_mapped(ctx, (u32)a0 >> X86_PAGE_SHIFT) ||
                !x86_page_mapped(ctx, (u32)(a0 + 1) >> X86_PAGE_SHIFT))
                return fail(0, s0 ? a0 : 0);
            if (!s1 || a1 + 2 > arena_end ||
                !x86_page_mapped(ctx, (u32)a1 >> X86_PAGE_SHIFT) ||
                !x86_page_mapped(ctx, (u32)(a1 + 1) >> X86_PAGE_SHIFT))
                return fail(0, s1 ? a1 : 0);
            const u16 c0 = fold((u16)ctx->mem.base[a0] | ((u16)ctx->mem.base[a0 + 1] << 8));
            const u16 c1 = fold((u16)ctx->mem.base[a1] | ((u16)ctx->mem.base[a1 + 1] << 8));
            if (c0 != c1) { *out = (u32)((int)c0 - (int)c1); return true; }
            if (c0 == 0) { *out = 0; return true; }
        }
        *out = 0;
        return true;
    }
    return false;
}

#include "x86_vc10_exception.inc"

static inline void* x86_ptr(x86_context* ctx, uint32_t va) {
    return (va && x86_span_mapped(ctx, va, 1)) ? (void*)(ctx->mem.base + va) : nullptr;
}

static int x86_special_crt_cpp_and_seh(x86_context* ctx, const char* module,
                                       const char* symbol, const uint32_t* args,
                                       uint32_t* out) {
    if (!symbol) return 0;

    if (mod_eq(module, "msvcr100"))
        if (const auto* method = trt_pe32_find_vc10_exception(symbol, true))
            return x86_handle_vc10_exception(ctx, *method, args, out);
    if (mod_eq(module, "msvcrt"))
        if (const auto* method = trt_pe32_find_msvcrt_exception(symbol, true))
            return x86_handle_vc10_exception(ctx, *method, args, out);

    // RaiseException: handle entirely inside 32-bit guest SEH, never host OS ::RaiseException.
    if (mod_eq(module, "kernel32") || mod_eq(module, "kernelbase")) {
        if (sym_eq(symbol, "RaiseException")) {
            if (args[0] == 0x406D1388u) { *out = 0; return 1; } // SetThreadName
            uint32_t n = args[2];
            if (n > 15u) n = 15u;
            uint32_t params[15] = {0};
            if (n && args[3] && x86_span_mapped(ctx, args[3], n * 4u)) {
                for (uint32_t i = 0; i < n; ++i)
                    params[i] = x86_mem_read32(ctx, args[3] + i * 4u);
            } else {
                n = 0;
            }
            x86_raise_guest_or_halt(ctx, args[0], args[1], n, params, "RaiseException");
            *out = 0;
            return 1;
        }
        return 0;
    }

    const bool is_crt =
        mod_eq(module, "msvcrt") || mod_eq(module, "ucrtbase") ||
        mod_eq(module, "ucrtbased") ||
        strncasecmp(module, "msvcr", 5) == 0 ||
        strncasecmp(module, "api-ms-win-crt-", 15) == 0;
    const bool is_vcrt = strncasecmp(module, "vcruntime140", 12) == 0;
    const bool is_msvcp = strncasecmp(module, "msvcp", 5) == 0;
    if (!is_crt && !is_vcrt && !is_msvcp && symbol[0] != '?') return 0;

    if (x86_handle_ci_math(ctx, symbol, out)) return 1;
    if (x86_handle_libm_sse2(ctx, symbol, out)) return 1;
    if (sym_eq(symbol, "_adjust_fdiv")) {
        // MSVCRT startup sets the x87 precision for division; the
        // emulator already computes in host double (53-bit), so there
        // is nothing to adjust. (Sekiro CRT init calls this.)
        *out = 0;
        return 1;
    }
    if (sym_eq(symbol, "_ftol") || sym_eq(symbol, "_ftol2") || sym_eq(symbol, "_ftol2_sse")) {
        // MSVCRT double->int/int64: ST(0) truncated toward zero, pops x87 stack.
        // _ftol returns 32-bit in EAX; _ftol2/_ftol2_sse return 64-bit in EDX:EAX.
        double v = ctx->regs.fpu[ctx->regs.fpu_top & 7];
        int t0 = ctx->regs.fpu_top & 7;
        ctx->regs.fpu_tags[t0] = 3; // empty
        ctx->regs.fpu_top = (uint32_t)((ctx->regs.fpu_top + 1) & 7);
        if (sym_eq(symbol, "_ftol")) {
            int32_t r;
            if (std::isnan(v) || v >= 2147483648.0 || v < -2147483648.0) {
                r = (int32_t)0x80000000;
            } else {
                r = (int32_t)std::trunc(v);
            }
            *out = (uint32_t)r;
        } else {
            int64_t r64;
            if (std::isnan(v) || v >= 9223372036854775808.0 || v < -9223372036854775808.0) {
                r64 = (int64_t)0x8000000000000000ULL;
            } else {
                r64 = (int64_t)std::trunc(v);
            }
            ctx->regs.edx = (uint32_t)((uint64_t)r64 >> 32);
            *out = (uint32_t)(uint64_t)r64;
        }
        return 1;
    }

    if (sym_eq(symbol, "_setjmp") || sym_eq(symbol, "_setjmp3")) {
        uint32_t env = args[0];
        if (env && x86_span_mapped(ctx, env, 32)) {
            uint32_t caller_eip = ctx->regs.esp ? x86_mem_read32(ctx, ctx->regs.esp) : 0;
            uint32_t caller_esp = ctx->regs.esp ? (ctx->regs.esp + 4u) : 0;
            uint32_t fs0 = (ctx->regs.fs_base && x86_span_mapped(ctx, ctx->regs.fs_base, 4))
                           ? x86_mem_read32(ctx, ctx->regs.fs_base) : 0xFFFFFFFFu;
            x86_mem_write32(ctx, env + 0u, ctx->regs.ebp);
            x86_mem_write32(ctx, env + 4u, ctx->regs.ebx);
            x86_mem_write32(ctx, env + 8u, ctx->regs.edi);
            x86_mem_write32(ctx, env + 12u, ctx->regs.esi);
            x86_mem_write32(ctx, env + 16u, caller_esp);
            x86_mem_write32(ctx, env + 20u, caller_eip);
            x86_mem_write32(ctx, env + 24u, fs0);
            x86_mem_write32(ctx, env + 28u, 0xFFFFFFFFu);
        }
        *out = 0;
        return 1;
    }
    if (sym_eq(symbol, "longjmp")) {
        uint32_t env = args[0];
        uint32_t val = args[1] ? args[1] : 1u;
        if (env && x86_span_mapped(ctx, env, 32)) {
            uint32_t neip = x86_mem_read32(ctx, env + 20u);
            uint32_t nesp = x86_mem_read32(ctx, env + 16u);
            if (neip && x86_span_mapped(ctx, neip, 1) && !trt_pe32_is_trap(neip)) {
                ctx->regs.ebp = x86_mem_read32(ctx, env + 0u);
                ctx->regs.ebx = x86_mem_read32(ctx, env + 4u);
                ctx->regs.edi = x86_mem_read32(ctx, env + 8u);
                ctx->regs.esi = x86_mem_read32(ctx, env + 12u);
                ctx->regs.esp = nesp;
                ctx->regs.eip = neip;
                uint32_t fs0 = x86_mem_read32(ctx, env + 24u);
                if (ctx->regs.fs_base && x86_span_mapped(ctx, ctx->regs.fs_base, 4))
                    x86_mem_write32(ctx, ctx->regs.fs_base, fs0);
                ctx->regs.eax = val;
                *out = val;
                return 1;
            }
        }
        ctx->execution = X86_EXEC_GUEST_ERROR;
        ctx->running = 0;
        *out = 0;
        return 1;
    }

    if (sym_eq(symbol, "??2@YAPAXI@Z") || sym_eq(symbol, "??_U@YAPAXI@Z")) {
        *out = x86_guest_alloc(ctx, args[0] ? args[0] : 1u, 0);
        return 1;
    }
    if (sym_eq(symbol, "??3@YAXPAX@Z") || sym_eq(symbol, "??3@YAXPAXI@Z") ||
        sym_eq(symbol, "??_V@YAXPAX@Z") || sym_eq(symbol, "??_V@YAXPAXI@Z")) {
        if (args[0]) x86_guest_free(ctx, args[0]);
        *out = 0;
        return 1;
    }

    if (sym_eq(symbol, "_initterm") || sym_eq(symbol, "_initterm_e")) {
        const bool check_rc = sym_eq(symbol, "_initterm_e");
        uint32_t cur = args[0], end = args[1];
        for (; cur < end && ctx->running; cur += 4u) {
            if (!x86_span_mapped(ctx, cur, 4u)) break;
            uint32_t fn = x86_mem_read32(ctx, cur);
            if (!fn || !x86_span_mapped(ctx, fn, 1)) continue;
            uint32_t rc = x86_call_guest(ctx, fn, nullptr, 0);
            if (check_rc && rc != 0) { *out = rc; return 1; }
        }
        *out = 0;
        return 1;
    }

    if (sym_eq(symbol, "_initialize_onexit_table")) {
        if (args[0] && x86_span_mapped(ctx, args[0], 12)) {
            uint32_t buf = x86_guest_alloc(ctx, 16u * 4u, 1);
            x86_mem_write32(ctx, args[0] + 0u, buf);
            x86_mem_write32(ctx, args[0] + 4u, buf);
            x86_mem_write32(ctx, args[0] + 8u, buf ? (buf + 16u * 4u) : 0u);
        }
        *out = 0;
        return 1;
    }
    if (sym_eq(symbol, "_register_onexit_function")) {
        if (args[0] && x86_span_mapped(ctx, args[0], 12) && args[1]) {
            uint32_t first = x86_mem_read32(ctx, args[0] + 0u);
            uint32_t last = x86_mem_read32(ctx, args[0] + 4u);
            uint32_t end = x86_mem_read32(ctx, args[0] + 8u);
            if (last + 4u > end) {
                uint32_t old_bytes = (end > first) ? (end - first) : 0u;
                uint32_t used_bytes = (last >= first) ? (last - first) : 0u;
                uint32_t new_bytes = old_bytes ? (old_bytes * 2u) : 64u;
                uint32_t nbuf = first ? x86_guest_realloc(ctx, first, new_bytes, 1)
                                      : x86_guest_alloc(ctx, new_bytes, 1);
                if (nbuf) {
                    first = nbuf;
                    last = first + used_bytes;
                    end = first + new_bytes;
                    x86_mem_write32(ctx, args[0] + 0u, first);
                    x86_mem_write32(ctx, args[0] + 4u, last);
                    x86_mem_write32(ctx, args[0] + 8u, end);
                }
            }
            if (last && last + 4u <= end) {
                x86_mem_write32(ctx, last, args[1]);
                x86_mem_write32(ctx, args[0] + 4u, last + 4u);
                *out = 0;
                return 1;
            }
        }
        *out = (uint32_t)-1;
        return 1;
    }
    if (sym_eq(symbol, "_execute_onexit_table")) {
        if (args[0] && x86_span_mapped(ctx, args[0], 12)) {
            uint32_t first = x86_mem_read32(ctx, args[0] + 0u);
            uint32_t last = x86_mem_read32(ctx, args[0] + 4u);
            if (first && first != (uint32_t)-1 && last > first) {
                for (uint32_t p = last; p > first && ctx->running; ) {
                    p -= 4u;
                    uint32_t fn = x86_mem_read32(ctx, p);
                    if (fn && fn != (uint32_t)-1 && x86_span_mapped(ctx, fn, 1))
                        x86_call_guest(ctx, fn, nullptr, 0);
                }
                x86_mem_write32(ctx, args[0] + 4u, first);
            }
        }
        *out = 0;
        return 1;
    }
    if (sym_eq(symbol, "atexit") || sym_eq(symbol, "_onexit") || sym_eq(symbol, "_crt_atexit")) {
        x86_crt_state& st = x86_crt_for(ctx);
        if (args[0]) st.atexit_fns.push_back(args[0]);
        *out = sym_eq(symbol, "_onexit") ? args[0] : 0u;
        return 1;
    }

    if (sym_eq(symbol, "__getmainargs") || sym_eq(symbol, "__wgetmainargs")) {
        const bool wide = sym_eq(symbol, "__wgetmainargs");
        x86_crt_state& st = x86_crt_for(ctx);
        x86_crt_ensure_argv(ctx, st);
        int argc = st.argc_va ? (int)x86_mem_read32(ctx, st.argc_va) : 1;
        if (args[0] && x86_span_mapped(ctx, args[0], 4)) x86_mem_write32(ctx, args[0], (uint32_t)argc);
        if (args[1] && x86_span_mapped(ctx, args[1], 4)) x86_mem_write32(ctx, args[1], wide ? st.wargv_va : st.argv_va);
        if (args[2] && x86_span_mapped(ctx, args[2], 4)) x86_mem_write32(ctx, args[2], wide ? st.wenv_va : st.env_va);
        *out = 0;
        return 1;
    }
    if (sym_eq(symbol, "_configure_narrow_argv") || sym_eq(symbol, "_configure_wide_argv")) {
        x86_crt_state& st = x86_crt_for(ctx);
        x86_crt_ensure_argv(ctx, st);
        *out = 0;
        return 1;
    }
    if (sym_eq(symbol, "_get_initial_narrow_environment") || sym_eq(symbol, "__p__environ")) {
        x86_crt_state& st = x86_crt_for(ctx);
        x86_crt_ensure_argv(ctx, st);
        *out = st.env_va;
        return 1;
    }
    if (sym_eq(symbol, "_get_initial_wide_environment") || sym_eq(symbol, "__p__wenviron")) {
        x86_crt_state& st = x86_crt_for(ctx);
        x86_crt_ensure_argv(ctx, st);
        *out = st.wenv_va;
        return 1;
    }
    if (sym_eq(symbol, "__p__fmode") || sym_eq(symbol, "__p__commode") ||
        sym_eq(symbol, "__p__acmdln")) {
        // MSVCRT data exports: pointers to the CRT globals. The cells
        // live in guest memory at stable addresses, so the guest CRT
        // init and _set_fmode/_set_commode see the same values the
        // guest reads back. (Sekiro CRT init reads all three.)
        x86_crt_state& st = x86_crt_for(ctx);
        x86_crt_ensure_argv(ctx, st);
        if (sym_eq(symbol, "__p__fmode")) {
            if (!st.fmode_va) {
                st.fmode_va = x86_guest_alloc(ctx, 4u, 1);
                if (st.fmode_va) x86_mem_write32(ctx, st.fmode_va, 0x4000u); // _O_TEXT
            }
            *out = st.fmode_va;
        } else if (sym_eq(symbol, "__p__commode")) {
            if (!st.commode_va) {
                st.commode_va = x86_guest_alloc(ctx, 4u, 1);
                if (st.commode_va) x86_mem_write32(ctx, st.commode_va, 0u); // deferred commit
            }
            *out = st.commode_va;
        } else {
            if (!st.acmdln_va) {
                st.acmdln_va = x86_guest_alloc(ctx, 4u, 1);
                if (st.acmdln_va) x86_mem_write32(ctx, st.acmdln_va, st.cmd_a_va);
            }
            *out = st.acmdln_va;
        }
        return 1;
    }
    if (sym_eq(symbol, "__p__daylight")) {
        *out = x86_daylight_data(ctx);
        return 1;
    }
    if (sym_eq(symbol, "__lconv_init")) {
        *out = 0;
        return 1;
    }
    if (sym_eq(symbol, "_pclose")) {
        trt_crt_errno_set(9);
        *out = (uint32_t)-1;
        return 1;
    }
    if (sym_eq(symbol, "_wpopen") || sym_eq(symbol, "_popen")) {
        trt_crt_errno_set(13);
        *out = 0;
        return 1;
    }
    if (sym_eq(symbol, "time")) {
        const uint32_t t32 = (uint32_t)(int32_t)trt_crt_time64(nullptr);
        if (args[0] && x86_span_mapped(ctx, args[0], 4u)) x86_mem_write32(ctx, args[0], t32);
        *out = t32;
        return 1;
    }
    if (sym_eq(symbol, "gmtime") || sym_eq(symbol, "localtime")) {
        if (!args[0] || !x86_span_mapped(ctx, args[0], 4u)) { *out = 0; return 1; }
        const int64_t secs = (int64_t)(int32_t)x86_mem_read32(ctx, args[0]);
        trt_crt_tm tmv{};
        int err = 0;
        const int rc = sym_eq(symbol, "gmtime")
            ? trt_crt_gmtime64_fill(&secs, &tmv)
            : trt_crt_localtime64_fill(&secs, &tmv, &err);
        if (rc != 0) { if (err) trt_crt_errno_set(err); *out = 0; return 1; }
        x86_crt_state& st = x86_crt_for(ctx);
        if (!st.tm_va) st.tm_va = x86_guest_alloc(ctx, 36u, 1);
        if (!st.tm_va) { *out = 0; return 1; }
        const i32* f = &tmv.tm_sec;
        for (int i = 0; i < 9; ++i) x86_mem_write32(ctx, st.tm_va + (uint32_t)i * 4u, (uint32_t)f[i]);
        *out = st.tm_va;
        return 1;
    }
    if (sym_eq(symbol, "mktime")) {
        if (!args[0] || !x86_span_mapped(ctx, args[0], 36u)) { *out = (uint32_t)-1; return 1; }
        trt_crt_tm tmv{};
        i32* f = &tmv.tm_sec;
        for (int i = 0; i < 9; ++i) f[i] = (i32)x86_mem_read32(ctx, args[0] + (uint32_t)i * 4u);
        int err = 0;
        const int64_t secs = trt_crt_mktime64(&tmv, &err);
        if (err) trt_crt_errno_set(err);
        if (secs >= 0) {
            for (int i = 0; i < 9; ++i) x86_mem_write32(ctx, args[0] + (uint32_t)i * 4u, (uint32_t)f[i]);
        }
        *out = (uint32_t)(int32_t)secs;
        return 1;
    }
    if (sym_eq(symbol, "strtod")) {
        char buf[512];
        size_t len = 0;
        if (args[0]) {
            while (len + 1 < sizeof(buf) && x86_span_mapped(ctx, args[0] + (uint32_t)len, 1u)) {
                const char ch = (char)x86_mem_read8(ctx, args[0] + (uint32_t)len);
                buf[len++] = ch;
                if (ch == '\0') break;
            }
        }
        buf[len < sizeof(buf) ? len : sizeof(buf) - 1] = '\0';
        char* end = nullptr;
        const double val = args[0] ? strtod(buf, &end) : 0.0;
        if (args[1] && x86_span_mapped(ctx, args[1], 4u))
            x86_mem_write32(ctx, args[1], (args[0] && end) ? args[0] + (uint32_t)(end - buf) : args[0]);
        ctx->regs.fpu_top = (ctx->regs.fpu_top + 7u) & 7u;
        ctx->regs.fpu[ctx->regs.fpu_top] = val;
        ctx->regs.fpu_tags[ctx->regs.fpu_top] = 0;
        *out = 0;
        return 1;
    }
    if (sym_eq(symbol, "_fpclass")) {
        const uint64_t bits = (uint64_t)args[0] | ((uint64_t)args[1] << 32);
        const bool neg = (bits >> 63) != 0;
        const uint32_t exp = (uint32_t)((bits >> 52) & 0x7FFu);
        const uint64_t frac = bits & 0x000FFFFFFFFFFFFFull;
        if (exp == 0x7FFu) {
            *out = (frac == 0) ? (neg ? 0x0004u : 0x0200u) : ((frac & 0x0008000000000000ull) ? 0x0002u : 0x0001u);
        } else if (exp == 0) {
            *out = (frac == 0) ? (neg ? 0x0020u : 0x0040u) : (neg ? 0x0010u : 0x0080u);
        } else {
            *out = neg ? 0x0008u : 0x0100u;
        }
        return 1;
    }
    if (sym_eq(symbol, "__p___argc") || sym_eq(symbol, "__p___argv") ||
        sym_eq(symbol, "__p___wargv") || sym_eq(symbol, "__p___initenv") ||
        sym_eq(symbol, "___lc_codepage_func")) {
        x86_crt_state& st = x86_crt_for(ctx);
        x86_crt_ensure_argv(ctx, st);
        if (sym_eq(symbol, "__p___argc")) *out = st.argc_va;
        else if (sym_eq(symbol, "__p___argv")) *out = st.argv_va; // returns ptr-to-argv in __p___argv!
        else if (sym_eq(symbol, "__p___wargv")) *out = st.wargv_va;
        else if (sym_eq(symbol, "__p___initenv")) *out = st.env_va;
        else *out = st.lc_cp_va;
        if (sym_eq(symbol, "__p___argv") || sym_eq(symbol, "__p___wargv") ||
            sym_eq(symbol, "__p___initenv")) {
            uint32_t box = x86_guest_alloc(ctx, 4u, 1);
            if (box) x86_mem_write32(ctx, box, *out);
            *out = box;
        }
        return 1;
    }
    if (sym_eq(symbol, "_get_narrow_winmain_command_line")) {
        x86_crt_state& st = x86_crt_for(ctx);
        x86_crt_ensure_argv(ctx, st);
        *out = st.cmd_a_va;
        return 1;
    }
    if (sym_eq(symbol, "_get_wide_winmain_command_line")) {
        x86_crt_state& st = x86_crt_for(ctx);
        x86_crt_ensure_argv(ctx, st);
        *out = st.cmd_w_va;
        return 1;
    }
    if (sym_eq(symbol, "_set_invalid_parameter_handler") ||
        sym_eq(symbol, "?_set_new_handler@@YAP6AHI@ZP6AHI@Z@Z")) {
        *out = 0;
        return 1;
    }
    if (sym_eq(symbol, "_set_abort_behavior")) {
        *out = args[0] & args[1];
        return 1;
    }
    if (sym_eq(symbol, "memcpy_s")) {
        uint32_t dst_va = args[0], dst_sz = args[1], src_va = args[2], cnt = args[3];
        if (!dst_va || !src_va || cnt > dst_sz) { *out = 22; return 1; }
        void* d = x86_ptr(ctx, dst_va);
        const void* s = x86_ptr(ctx, src_va);
        if (!d || !s) { *out = 22; return 1; }
        memcpy(d, s, cnt);
        *out = 0;
        return 1;
    }
    if (sym_eq(symbol, "wcscat_s")) {
        uint16_t* dst = (uint16_t*)x86_ptr(ctx, args[0]);
        uint32_t cap = args[1];
        const uint16_t* src = (const uint16_t*)x86_ptr(ctx, args[2]);
        if (!dst || !src || cap == 0) { *out = 22; return 1; }
        uint32_t dlen = 0;
        while (dlen < cap && dst[dlen]) ++dlen;
        uint32_t slen = 0;
        while (src[slen] && dlen + slen + 1 < cap) {
            dst[dlen + slen] = src[slen];
            ++slen;
        }
        if (dlen + slen >= cap) { dst[0] = 0; *out = 34; return 1; }
        dst[dlen + slen] = 0;
        *out = 0;
        return 1;
    }
    if (sym_eq(symbol, "_mbsnbcpy_s")) {
        char* dst = (char*)x86_ptr(ctx, args[0]);
        uint32_t dsz = args[1];
        const char* src = (const char*)x86_ptr(ctx, args[2]);
        uint32_t cnt = args[3];
        if (!dst || !src || dsz == 0) { *out = 22; return 1; }
        uint32_t n = (cnt < dsz - 1) ? cnt : (dsz - 1);
        uint32_t i = 0;
        for (; i < n && src[i]; ++i) dst[i] = src[i];
        dst[i] = 0;
        *out = 0;
        return 1;
    }
    if (sym_eq(symbol, "_mbsstr")) {
        const char* hay = (const char*)x86_ptr(ctx, args[0]);
        const char* ndl = (const char*)x86_ptr(ctx, args[1]);
        if (!hay || !ndl) { *out = 0; return 1; }
        const char* hit = strstr(hay, ndl);
        *out = hit ? (args[0] + (uint32_t)(hit - hay)) : 0;
        return 1;
    }
    if (sym_eq(symbol, "mbstowcs_s")) {
        uint32_t* out_cnt = (uint32_t*)x86_ptr(ctx, args[0]);
        uint16_t* dst = (uint16_t*)x86_ptr(ctx, args[1]);
        uint32_t dsz = args[2];
        const char* src = (const char*)x86_ptr(ctx, args[3]);
        uint32_t max_c = args[4];
        if (!src) { *out = 22; return 1; }
        uint32_t slen = (uint32_t)strlen(src);
        uint32_t n = (max_c == 0xFFFFFFFFu || max_c > slen) ? slen : max_c;
        if (!dst) {
            if (out_cnt) *out_cnt = n + 1;
            *out = 0;
            return 1;
        }
        if (dsz == 0) { *out = 22; return 1; }
        uint32_t copy = (n < dsz - 1) ? n : (dsz - 1);
        for (uint32_t i = 0; i < copy; ++i) dst[i] = (uint16_t)(uint8_t)src[i];
        dst[copy] = 0;
        if (out_cnt) *out_cnt = copy + 1;
        *out = 0;
        return 1;
    }
    if (sym_eq(symbol, "??8type_info@@QBE_NABV0@@Z")) {
        const char* a = (const char*)x86_ptr(ctx, ctx->regs.ecx + 8);
        const char* b = (const char*)x86_ptr(ctx, args[0] + 8);
        *out = (a && b && strcmp(a, b) == 0) ? 1u : 0u;
        return 1;
    }
    if (sym_eq(symbol, "_ui64toa")) {
        uint64_t val = (uint64_t)args[0] | ((uint64_t)args[1] << 32);
        char* buf = (char*)x86_ptr(ctx, args[2]);
        int radix = (int)args[3];
        if (buf) {
            if (radix == 16) snprintf(buf, 32, "%llx", (unsigned long long)val);
            else snprintf(buf, 32, "%llu", (unsigned long long)val);
        }
        *out = args[2];
        return 1;
    }
    if (sym_eq(symbol, "strtok")) {
        static thread_local uint32_t s_tok_va = 0;
        uint32_t cur = args[0] ? args[0] : s_tok_va;
        const char* delim = (const char*)x86_ptr(ctx, args[1]);
        if (!cur || !delim) { *out = 0; return 1; }
        char* p = (char*)x86_ptr(ctx, cur);
        if (!p) { *out = 0; return 1; }
        while (*p && strchr(delim, *p)) { ++p; ++cur; }
        if (!*p) { s_tok_va = 0; *out = 0; return 1; }
        uint32_t tok = cur;
        while (*p && !strchr(delim, *p)) { ++p; ++cur; }
        if (*p) { *p = 0; s_tok_va = cur + 1; } else { s_tok_va = 0; }
        *out = tok;
        return 1;
    }
    if (sym_eq(symbol, "_difftime64")) {
        int64_t t1 = (int64_t)((uint64_t)args[0] | ((uint64_t)args[1] << 32));
        int64_t t0 = (int64_t)((uint64_t)args[2] | ((uint64_t)args[3] << 32));
        double d = (double)(t1 - t0);
        int top = (int)((ctx->regs.fpu_top - 1) & 7);
        ctx->regs.fpu_top = (uint32_t)top;
        ctx->regs.fpu[top] = d;
        ctx->regs.fpu_tags[top] = 0;
        *out = 0;
        return 1;
    }
    if (sym_eq(symbol, "?_Orphan_all@_Container_base0@std@@QAEXXZ") ||
        sym_eq(symbol, "?_Swap_all@_Container_base0@std@@QAEXAAU12@@Z") ||
        sym_eq(symbol, "??1_Container_base12@std@@QAE@XZ")) {
        *out = 0;
        return 1;
    }
    if (sym_eq(symbol, "??0_Container_base12@std@@QAE@XZ") ||
        sym_eq(symbol, "??0id@locale@std@@QAE@I@Z")) {
        uint32_t* self = (uint32_t*)x86_ptr(ctx, ctx->regs.ecx);
        if (self) *self = sym_eq(symbol, "??0id@locale@std@@QAE@I@Z") ? args[0] : 0;
        *out = ctx->regs.ecx;
        return 1;
    }
    if (sym_eq(symbol, "?max@?$numeric_limits@I@std@@SAIXZ")) {
        *out = 0xFFFFFFFFu;
        return 1;
    }
    if (sym_eq(symbol, "?max@?$numeric_limits@M@std@@SAMXZ")) {
        int top = (int)((ctx->regs.fpu_top - 1) & 7);
        ctx->regs.fpu_top = (uint32_t)top;
        ctx->regs.fpu[top] = 3.402823466e+38;
        ctx->regs.fpu_tags[top] = 0;
        *out = 0;
        return 1;
    }
    if (sym_eq(symbol, "?_Syserror_map@std@@YAPBDH@Z") ||
        sym_eq(symbol, "?_Winerror_map@std@@YAPBDH@Z")) {
        *out = 0;
        return 1;
    }
    if (sym_eq(symbol, "__set_app_type") || sym_eq(symbol, "__setusermatherr")) {
        *out = 0;
        return 1;
    }
    if (sym_eq(symbol, "_set_new_mode") || sym_eq(symbol, "?_set_new_mode@@YAHH@Z")) {
        x86_crt_state& st = x86_crt_for(ctx);
        int old = st.new_mode;
        st.new_mode = (int)args[0];
        *out = (uint32_t)old;
        return 1;
    }
    if (sym_eq(symbol, "_controlfp") || sym_eq(symbol, "_controlfp_s")) {
        x86_crt_state& st = x86_crt_for(ctx);
        if (sym_eq(symbol, "_controlfp")) {
            uint32_t mask = args[1], val = args[0];
            st.fpu_cw = (st.fpu_cw & ~mask) | (val & mask);
            *out = st.fpu_cw;
        } else {
            uint32_t mask = args[2], val = args[1];
            st.fpu_cw = (st.fpu_cw & ~mask) | (val & mask);
            if (args[0] && x86_span_mapped(ctx, args[0], 4))
                x86_mem_write32(ctx, args[0], st.fpu_cw);
            *out = 0;
        }
        return 1;
    }
    if (sym_eq(symbol, "_lock") || sym_eq(symbol, "_unlock")) {
        x86_crt_state& st = x86_crt_for(ctx);
        uint32_t idx = args[0] % 64u;
        if (sym_eq(symbol, "_lock")) st.crt_locks[idx].lock();
        else st.crt_locks[idx].unlock();
        *out = 0;
        return 1;
    }
    if (sym_eq(symbol, "_XcptFilter")) { *out = 0; return 1; }
    if (sym_eq(symbol, "signal")) { *out = 0; return 1; }
    if (sym_eq(symbol, "raise")) {
        // Run 417: x86 signal() above records no handler, so raise() takes
        // the default action: terminate, like abort. Never fake-return.
        if (ctx->log) ctx->log("x86: msvcrt raise() default action");
        ctx->execution = X86_EXEC_GUEST_ERROR;
        ctx->running = 0;
        *out = 0; return 1;
    }

    if (sym_eq(symbol, "qsort") || sym_eq(symbol, "qsort_s") || sym_eq(symbol, "bsearch")) {
        const bool secure = sym_eq(symbol, "qsort_s");
        const bool is_bsearch = sym_eq(symbol, "bsearch");
        uint32_t key = is_bsearch ? args[0] : 0u;
        uint32_t base = is_bsearch ? args[1] : args[0];
        uint32_t num = is_bsearch ? args[2] : args[1];
        uint32_t sz = is_bsearch ? args[3] : args[2];
        uint32_t cmp = is_bsearch ? args[4] : args[3];
        if (!base || !num || !sz || !cmp || num > UINT32_MAX / sz ||
            !x86_nt_span(ctx, base, num * sz) || !x86_span_mapped(ctx, cmp, 1)) {
            *out = 0;
            return 1;
        }
        if (is_bsearch) {
            uint32_t lo = 0, hi = num;
            while (lo < hi && ctx->running) {
                uint32_t mid = lo + (hi - lo) / 2u;
                uint32_t cargs[2] = { key, base + mid * sz };
                int32_t r = (int32_t)x86_call_guest(ctx, cmp, cargs, 2);
                if (r == 0) { *out = cargs[1]; return 1; }
                if (r < 0) hi = mid; else lo = mid + 1u;
            }
            *out = 0;
            return 1;
        }
        std::vector<uint8_t> tmp(sz);
        uint32_t cur_va = x86_guest_alloc(ctx, sz, 0);
        if (cur_va) {
            for (uint32_t gap = num / 2u; gap > 0 && ctx->running; gap /= 2u) {
                for (uint32_t i = gap; i < num && ctx->running; ++i) {
                    memcpy(tmp.data(), ctx->mem.base + base + i * sz, sz);
                    memcpy(ctx->mem.base + cur_va, tmp.data(), sz);
                    uint32_t j = i;
                    while (j >= gap && ctx->running) {
                        uint32_t prev_va = base + (j - gap) * sz;
                        uint32_t cargs[3] = { secure ? args[4] : 0, prev_va, cur_va };
                        if ((int32_t)x86_call_guest(ctx, cmp, cargs + !secure, secure ? 3 : 2) <= 0) break;
                        memcpy(ctx->mem.base + base + j * sz, ctx->mem.base + prev_va, sz);
                        j -= gap;
                    }
                    memcpy(ctx->mem.base + base + j * sz, ctx->mem.base + cur_va, sz);
                }
            }
            x86_guest_free(ctx, cur_va);
        }
        *out = 0;
        return 1;
    }

    // vcruntime140* runtime & SEH / C++ EH / RTTI
    if (is_vcrt && (sym_eq(symbol, "__std_type_info_compare") ||
                    sym_eq(symbol, "__std_type_info_hash"))) {
        const bool compare = sym_eq(symbol, "__std_type_info_compare");
        *out = 0;
        if (compare && args[0] == args[1]) return 1;
        const char* names[2]{};
        for (unsigned i = 0; i < (compare ? 2u : 1u); ++i) {
            u64 end = args[i];
            // Skip the cached name pointer and the first byte of the mangled name.
            if (!x86_nt_span(ctx, args[i], 6u) || !x86_ansi_string_end(ctx, args[i] + 5u, &end)) {
                const u32 params[] = {0, static_cast<u32>(end)};
                x86_raise_guest_or_halt(ctx, 0xc0000005u, 0, 2, params, symbol);
                return 1;
            }
            names[i] = reinterpret_cast<const char*>(ctx->mem.base + args[i] + 5u);
        }
        *out = compare ? static_cast<u32>(strcmp(names[0], names[1]))
                       : trt_crt_type_hash32(names[0]);
        return 1;
    }
    if (sym_eq(symbol, "__std_exception_copy") || sym_eq(symbol, "__std_exception_destroy")) {
        const bool copy = sym_eq(symbol, "__std_exception_copy");
        const u32 source = args[0];
        const u32 target = copy ? args[1] : source;
        *out = 0;
        const auto fault = [&](u32 address, bool write) {
            const u32 params[] = {write ? 1u : 0u, address};
            x86_raise_guest_or_halt(ctx, 0xc0000005u, 0, 2, params, symbol);
            return 1;
        };
        if (!x86_nt_span(ctx, source, 5u)) return fault(source, false);
        if (!x86_nt_span(ctx, target, 5u)) return fault(target, true);
        u32 what = x86_mem_read32(ctx, source);
        const bool owns = what && x86_mem_read8(ctx, source + 4u);
        if (owns && copy) {
            u64 end;
            if (!x86_ansi_string_end(ctx, what, &end)) return fault(static_cast<u32>(end), false);
            const u32 bytes = static_cast<u32>(end - what + 1u);
            const u32 message = x86_guest_alloc(ctx, bytes, 0);
            if (message) memcpy(ctx->mem.base + message, ctx->mem.base + what, bytes);
            what = message;
        } else if (owns) {
            x86_guest_free(ctx, what);
        }
        x86_mem_write32(ctx, target, copy ? what : 0);
        x86_mem_write8(ctx, target + 4u, copy && owns);
        return 1;
    }
    if (sym_eq(symbol, "__current_exception") || sym_eq(symbol, "__current_exception_context")) {
        x86_crt_state& st = x86_crt_for(ctx);
        if (!st.cur_exc_va) st.cur_exc_va = x86_guest_alloc(ctx, 8u, 1);
        *out = sym_eq(symbol, "__current_exception") ? st.cur_exc_va : (st.cur_exc_va + 4u);
        return 1;
    }
    // Wine dlls/msvcrt/except_i386.c (_except_handler3 / _except_handler4_common,
    // @ 42c95e676ec8) & __CxxFrameHandler3: matches the engine's current EH
    // posture (decline-and-continue, ExceptionContinueSearch = 1). Full scope-table
    // walk is separate EH design work (wine-port-design.md section 7.3).
    if (sym_eq(symbol, "_except_handler4_common") || sym_eq(symbol, "__CxxFrameHandler3") ||
        sym_eq(symbol, "_except_handler3")) {
        *out = 1u; // ExceptionContinueSearch
        return 1;
    }
    // Ported from Wine dlls/msvcrt/except_i386.c (_EH_prolog, @ 42c95e676ec8),
    // matching the MSVC x86 ABI contract. No POSIX dependencies; links the
    // EXCEPTION_REGISTRATION_RECORD onto guest TEB FS:[0] (ctx->regs.fs_base).
    if (sym_eq(symbol, "_EH_prolog")) {
        const uint32_t esp_entry = ctx->regs.esp;
        if (ctx->mem.base && ctx->regs.fs_base &&
            x86_span_mapped(ctx, ctx->regs.fs_base, 4u) &&
            esp_entry >= 12u && esp_entry <= 0xFFFFFFFBu &&
            x86_span_mapped(ctx, esp_entry - 12u, 16u)) {
            const uint32_t ret_eip = x86_mem_read32(ctx, esp_entry);
            if (ret_eip && x86_span_mapped(ctx, ret_eip, 1u) && !trt_pe32_is_trap(ret_eip)) {
                const uint32_t handler = ctx->regs.eax;
                const uint32_t old_ebp = ctx->regs.ebp;
                const uint32_t prev_fs0 = x86_mem_read32(ctx, ctx->regs.fs_base);
                const uint32_t frame_va = esp_entry - 12u;
                x86_mem_write32(ctx, esp_entry - 4u, 0xFFFFFFFFu); // trylevel = -1
                x86_mem_write32(ctx, esp_entry - 8u, handler);     // registration.Handler
                x86_mem_write32(ctx, frame_va, prev_fs0);          // registration.Next
                x86_mem_write32(ctx, esp_entry, old_ebp);          // saved EBP
                x86_mem_write32(ctx, ctx->regs.fs_base, frame_va); // FS:[0] = frame_va
                ctx->regs.ebp = esp_entry;
                ctx->regs.esp = frame_va;
                ctx->regs.eip = ret_eip;
                ctx->regs.eax = ret_eip;
                *out = ret_eip;
                return 1;
            }
        }
        ctx->execution = X86_EXEC_GUEST_ERROR;
        ctx->running = 0;
        *out = 0;
        return 1;
    }
    if (sym_eq(symbol, "_CxxThrowException")) {
        uint32_t params[3] = { 0x19930520u, args[0], args[1] };
        x86_raise_guest_or_halt(ctx, 0xE06D7363u, 1u, 3u, params, "_CxxThrowException");
        *out = 0;
        return 1;
    }
    if (sym_eq(symbol, "__std_terminate") || sym_eq(symbol, "_purecall") ||
        sym_eq(symbol, "?_Throw_C_error@std@@YAXH@Z")) {
        if (ctx->log) ctx->log("x86: guest called terminate/_purecall/_Throw_C_error");
        ctx->execution = X86_EXEC_GUEST_ERROR;
        ctx->running = 0;
        *out = 0;
        return 1;
    }
    if (sym_eq(symbol, "__RTDynamicCast")) {
        *out = x86_guest_rtti_cast(ctx, args[0], (int32_t)args[1], args[3]);
        return 1;
    }
    if (sym_eq(symbol, "__RTCastToVoid")) {
        uint32_t p = args[0];
        if (!p || !x86_span_mapped(ctx, p, 4)) { *out = 0; return 1; }
        uint32_t vft = x86_mem_read32(ctx, p);
        uint32_t col = (vft >= 4 && x86_span_mapped(ctx, vft - 4, 4)) ? x86_mem_read32(ctx, vft - 4) : 0;
        uint32_t off = (col && x86_span_mapped(ctx, col, 8)) ? x86_mem_read32(ctx, col + 4) : 0;
        *out = p - off;
        return 1;
    }
    if (sym_eq(symbol, "__RTtypeid")) {
        uint32_t p = args[0];
        uint32_t vft = (p && x86_span_mapped(ctx, p, 4)) ? x86_mem_read32(ctx, p) : 0;
        uint32_t col = (vft >= 4 && x86_span_mapped(ctx, vft - 4, 4)) ? x86_mem_read32(ctx, vft - 4) : 0;
        *out = (col && x86_span_mapped(ctx, col, 16)) ? x86_mem_read32(ctx, col + 12) : 0;
        return 1;
    }
    if (sym_eq(symbol, "__vcrt_InitializeCriticalSectionEx")) {
        *out = 1u;
        return 1;
    }

    // MSVCP140 concurrency primitives & time
    if (strncmp(symbol, "_Mtx_", 5) == 0) {
        x86_crt_state& st = x86_crt_for(ctx);
        std::shared_ptr<std::recursive_mutex> mtx;
        {
            std::lock_guard<std::mutex> lk(st.mtx_tbl_guard);
            if (sym_eq(symbol, "_Mtx_destroy_in_situ") || sym_eq(symbol, "_Mtx_destroy")) {
                st.guest_mtx.erase(args[0]);
                *out = 0;
                return 1;
            }
            auto& sp = st.guest_mtx[args[0]];
            if (!sp) sp = std::make_shared<std::recursive_mutex>();
            mtx = sp;
        }
        if (sym_eq(symbol, "_Mtx_lock") || sym_eq(symbol, "_Mtx_timedlock")) mtx->lock();
        else if (sym_eq(symbol, "_Mtx_trylock")) { *out = mtx->try_lock() ? 0u : 1u; return 1; }
        else if (sym_eq(symbol, "_Mtx_unlock")) mtx->unlock();
        else if ((sym_eq(symbol, "_Mtx_init") || sym_eq(symbol, "_Mtx_init_in_situ")) &&
                 sym_eq(symbol, "_Mtx_init") && args[0] && x86_span_mapped(ctx, args[0], 4)) {
            x86_mem_write32(ctx, args[0], args[0]);
        }
        *out = 0;
        return 1;
    }
    // Note: msvcp140 _Cnd_* (6 symbols) now dispatch via x86_special_msvcp140
    // using trt_msvcp140_cnd_*; out-of-scope _Cnd_* are not stubbed.
// CRT generation tails (msvcr80/120 telemetry): self-contained helpers
    // each CRT expects to find in its own DLL — the RTTI-name cache cleaner
    // and the debugger hook are no-ops by design, _except1 is the x87
    // filter helper (0 = no special handling), the __crt* terminators stop
    // the guest like the terminate path above, and _set_se_translator /
    // _heapchk / memmove_s / _calloc_crt carry their real semantics.
    if (is_crt) {
        // _except1 is an eight-DWORD x86 call with a floating result.
        // Flags: overflow, underflow, divide by zero, invalid, inexact.
        if (mod_eq(module,"msvcr120") && sym_eq(symbol,"_except1")) {
            const u32 flags=args[0], masks=args[6];
            double result;
            memcpy(&result,args+4,8);
            constexpr u32 codes[]={0xc0000091,0xc0000093,0xc000008e,0xc0000090,0xc000008f};
            constexpr u16 status[]={8,16,4,1,32};
            for (unsigned i=0;i<5;i++) if (flags & (1u<<i)) {
                ctx->regs.fpu_sw|=status[i];
                if (!(masks & status[i])) {
                    x86_raise_guest_or_halt(ctx,codes[i],0,0,nullptr,"_except1");
                    *out=0;
                    return 1;
                }
            }
            if (flags&1) result=std::copysign(double(INFINITY),result);
            else if (flags&2) result=std::copysign(0.0,result);
            ctx->regs.fpu_top=(ctx->regs.fpu_top+7)&7;
            ctx->regs.fpu[ctx->regs.fpu_top]=result;
            ctx->regs.fpu_tags[ctx->regs.fpu_top]=0;
            *out=0;
            return 1;
        }
        if (sym_eq(symbol, "__clean_type_info_names_internal") ||
            sym_eq(symbol, "_crt_debugger_hook") ||
            sym_eq(symbol, "_except1")) {
            *out = 0;
            return 1;
        }
        if (sym_eq(symbol, "__crtUnhandledException") ||
            sym_eq(symbol, "__crtTerminateProcess")) {
            if (ctx->log) ctx->log("x86: guest CRT terminate/unhandled-exception");
            ctx->execution = X86_EXEC_GUEST_ERROR;
            ctx->running = 0;
            *out = 0;
            return 1;
        }
        if (sym_eq(symbol, "_calloc_crt")) {
            const uint32_t total = args[0] * args[1];
            if (args[0] && args[1] && total / args[1] != args[0]) {
                *out = 0;
                return 1;
            }
            *out = x86_guest_alloc(ctx, total, 1);
            return 1;
        }
        if (sym_eq(symbol, "?_set_se_translator@@YAP6AXIPAU_EXCEPTION_POINTERS@@@ZP6AXI0@Z@Z")) {
            x86_crt_state& st = x86_crt_for(ctx);
            *out = st.se_translator;
            st.se_translator = args[0];
            return 1;
        }
        if (sym_eq(symbol, "_heapchk")) {
            *out = (uint32_t)-2;  // _HEAPOK
            return 1;
        }
        if (sym_eq(symbol, "memmove_s")) {
            if (!args[0] || !args[2] || args[3] > args[1]) {
                *out = 22;  // EINVAL
                return 1;
            }
            if (args[3] && x86_span_mapped(ctx, args[0], args[3]) &&
                x86_span_mapped(ctx, args[2], args[3]))
                memmove(ctx->mem.base + args[0], ctx->mem.base + args[2],
                        args[3]);
            *out = 0;
            return 1;
        }
    }

    // CONCRT140 (telemetry: SMBX2): Concurrency::critical_section and
    // details::_Condition_variable with real blocking semantics. `this`
    // arrives in ECX (these are __thiscall); ctors return it, per MSVC.
    if (mod_eq(module, "concrt140")) {
        x86_crt_state& st = x86_crt_for(ctx);
        const uint32_t self = ctx->regs.ecx;
        auto get_cs = [&](uint32_t key) -> std::shared_ptr<x86_crt_state::concrt_cs> {
            std::lock_guard<std::mutex> lk(st.mtx_tbl_guard);
            auto& sp = st.guest_cs[key];
            if (!sp) sp = std::make_shared<x86_crt_state::concrt_cs>();
            return sp;
        };
        auto get_cv = [&](uint32_t key) -> std::shared_ptr<std::condition_variable_any> {
            std::lock_guard<std::mutex> lk(st.mtx_tbl_guard);
            auto& sp = st.guest_cnd[key];
            if (!sp) sp = std::make_shared<std::condition_variable_any>();
            return sp;
        };
        if (sym_eq(symbol, "??0critical_section@Concurrency@@QAE@XZ")) {
            get_cs(self);
            *out = self;
            return 1;
        }
        if (sym_eq(symbol, "??1critical_section@Concurrency@@QAE@XZ")) {
            std::lock_guard<std::mutex> lk(st.mtx_tbl_guard);
            st.guest_cs.erase(self);
            *out = self;
            return 1;
        }
        if (sym_eq(symbol, "?lock@critical_section@Concurrency@@QAEXXZ")) {
            auto cs = get_cs(self);
            cs->m.lock();
            ++cs->depth;
            *out = 0;
            return 1;
        }
        if (sym_eq(symbol, "?unlock@critical_section@Concurrency@@QAEXXZ")) {
            auto cs = get_cs(self);
            if (cs->depth > 0) --cs->depth;
            cs->m.unlock();
            *out = 0;
            return 1;
        }
        if (sym_eq(symbol, "?try_lock@critical_section@Concurrency@@QAE_NXZ")) {
            auto cs = get_cs(self);
            const bool ok = cs->m.try_lock();
            if (ok) ++cs->depth;
            *out = ok ? 1u : 0u;
            return 1;
        }
        if (sym_eq(symbol, "?try_lock_for@critical_section@Concurrency@@QAE_NI@Z")) {
            auto cs = get_cs(self);
            // std::recursive_mutex has no timed lock in this toolchain:
            // poll try_lock against a deadline (contention here is rare
            // and short; 1 ms granularity matches the API's own rounding).
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(args[0]);
            bool ok = false;
            for (;;) {
                if (cs->m.try_lock()) { ok = true; break; }
                if (std::chrono::steady_clock::now() >= deadline) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (ok) ++cs->depth;
            *out = ok ? 1u : 0u;
            return 1;
        }
        if (sym_eq(symbol, "??0_Condition_variable@details@Concurrency@@QAE@XZ")) {
            get_cv(self);
            *out = self;
            return 1;
        }
        if (sym_eq(symbol, "??1_Condition_variable@details@Concurrency@@QAE@XZ")) {
            std::lock_guard<std::mutex> lk(st.mtx_tbl_guard);
            st.guest_cnd.erase(self);
            *out = self;
            return 1;
        }
        if (sym_eq(symbol, "?notify_one@_Condition_variable@details@Concurrency@@QAEXXZ")) {
            get_cv(self)->notify_one();
            *out = 0;
            return 1;
        }
        if (sym_eq(symbol, "?notify_all@_Condition_variable@details@Concurrency@@QAEXXZ")) {
            get_cv(self)->notify_all();
            *out = 0;
            return 1;
        }
        if (sym_eq(symbol, "?wait@_Condition_variable@details@Concurrency@@QAEXAAVcritical_section@3@@Z") ||
            sym_eq(symbol, "?wait_for@_Condition_variable@details@Concurrency@@QAE_NAAVcritical_section@3@I@Z")) {
            const bool timed = strstr(symbol, "wait_for") != nullptr;
            auto cv = get_cv(self);
            auto cs = get_cs(args[0]);
            // Release the section completely (restoring its depth after),
            // waiting on a single held level like the OS primitive does.
            // Take the wait level first so ownership is continuous.
            const int depth = cs->depth;
            std::unique_lock<std::recursive_mutex> ul(cs->m);
            for (int i = 0; i < depth; ++i) cs->m.unlock();
            cs->depth = 0;
            bool signaled = true;
            if (timed) {
                signaled = cv->wait_for(ul, std::chrono::milliseconds(args[1])) ==
                           std::cv_status::no_timeout;
            } else {
                cv->wait(ul);
            }
            ul.unlock();
            for (int i = 0; i < depth; ++i) cs->m.lock();
            cs->depth = depth;
            *out = timed ? (signaled ? 1u : 0u) : 0u;
            return 1;
        }
        *out = 0;
        return 1;
    }

    if (sym_eq(symbol, "_Thrd_yield")) { std::this_thread::yield(); *out = 0; return 1; }
    if (sym_eq(symbol, "_Thrd_sleep")) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); *out = 0; return 1; }
    if (sym_eq(symbol, "_Thrd_id")) { *out = 1; return 1; }
    if (sym_eq(symbol, "_Thrd_hardware_concurrency")) { *out = 4; return 1; }
    if (sym_eq(symbol, "_Xtime_get_ticks")) {
        // Wine dlls/msvcp90/misc.c:635-643 @ 42c95e676ec8 + MSVC <chrono>:
        // 100-ns ticks since Unix epoch 1970-01-01 (NOT 1601 FILETIME epoch).
        auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        uint64_t ticks = static_cast<uint64_t>(ns / 100LL);
        ctx->regs.edx = (uint32_t)(ticks >> 32);
        *out = (uint32_t)(ticks & 0xFFFFFFFFu);
        return 1;
    }

    // MSVCP140 C++ STL / any unknown ?-mangled import: never jump into 64-bit host C++ DLLs.
// MSVCP80 (VS2005) std::string + allocator<char> (telemetry: Worms
    // Crazy Golf). x86 layout: _Bx union at +0 (16-byte SSO buffer or heap
    // pointer), _Mysize at +16, _Myres at +20; SSO capacity is 15. The
    // generic catch-all below returns `this` for the ctors without ever
    // initializing the object, so these run first for msvcp80.
    // Run 417: msvcp60 (VC6) std::basic_string<char> (Syberia). VC6 layout
    // differs from VS2005+: _Alval pad +0, _Ptr +4, _Len +8, _Res +12
    // (16 bytes), no SSO; heap buffer carries a refcount byte at _Ptr[-1]
    // (255 = frozen/owned); empty strings point at a static _Nullstr buffer
    // allocated once in guest memory ([255,0], _Ptr = base+1).
    if (mod_eq(module, "msvcp60")) {
        const uint32_t self = ctx->regs.ecx;
        static uint32_t nullstr_ptr = 0;
        auto nullstr = [&]() -> uint32_t {
            if (!nullstr_ptr) {
                const uint32_t base = x86_guest_alloc(ctx, 2, 0);
                if (base) {
                    ctx->mem.base[base] = (uint8_t)255;
                    ctx->mem.base[base + 1] = 0;
                    nullstr_ptr = base + 1;
                }
            }
            return nullstr_ptr;
        };
        auto s_ptr = [&](uint32_t s) -> uint32_t {
            return s ? x86_mem_read32(ctx, s + 4) : 0;
        };
        auto s_len = [&](uint32_t s) -> uint32_t {
            return s ? x86_mem_read32(ctx, s + 8) : 0;
        };
        auto s_read = [&](uint32_t s) -> std::string {
            const uint32_t p = s_ptr(s), n = s_len(s);
            if (!p || !n || !x86_span_mapped(ctx, p, n)) return std::string();
            return std::string(reinterpret_cast<const char*>(ctx->mem.base + p), n);
        };
        auto cstr_read = [&](uint32_t p, uint32_t n) -> std::string {
            if (!p) return std::string();
            if (n == 0xFFFFFFFFu) {
                n = 0;
                while (x86_span_mapped(ctx, p + n, 1) && ctx->mem.base[p + n]) ++n;
            }
            if (!n || !x86_span_mapped(ctx, p, n)) return std::string();
            return std::string(reinterpret_cast<const char*>(ctx->mem.base + p), n);
        };
        auto s_set = [&](uint32_t s, const std::string& v, bool fresh = false) {
            if (!s) return;
            if (!fresh) {
                const uint32_t p = s_ptr(s);
                if (p && p != nullstr() && x86_span_mapped(ctx, p - 1, 1) &&
                    ctx->mem.base[p - 1] == 255)
                    x86_guest_free(ctx, p - 1);
            }
            x86_mem_write32(ctx, s + 0, 0);
            if (v.empty()) {
                x86_mem_write32(ctx, s + 4, nullstr());
                x86_mem_write32(ctx, s + 8, 0);
                x86_mem_write32(ctx, s + 12, 0);
                return;
            }
            const uint32_t base = x86_guest_alloc(ctx, (uint32_t)v.size() + 2, 0);
            if (!base) {
                x86_mem_write32(ctx, s + 4, nullstr());
                x86_mem_write32(ctx, s + 8, 0);
                x86_mem_write32(ctx, s + 12, 0);
                return;
            }
            ctx->mem.base[base] = (uint8_t)255;
            memcpy(ctx->mem.base + base + 1, v.data(), v.size());
            ctx->mem.base[base + 1 + v.size()] = 0;
            x86_mem_write32(ctx, s + 4, base + 1);
            x86_mem_write32(ctx, s + 8, (uint32_t)v.size());
            x86_mem_write32(ctx, s + 12, (uint32_t)v.size());
        };
        const char* sym = symbol;
        auto pre = [&](const char* p) { return strncmp(sym, p, strlen(p)) == 0; };
        if (pre("??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@XZ")) {
            s_set(self, std::string(), true); *out = self; return 1;
        }
        if (pre("??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@PBD")) {
            s_set(self, cstr_read(args[0], 0xFFFFFFFFu), true); *out = self; return 1;
        }
        if (pre("??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@ABV01@@Z")) {
            s_set(self, s_read(args[0]), true); *out = self; return 1;
        }
        if (pre("??1?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@XZ") ||
            pre("?_Tidy@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@AAEX")) {
            s_set(self, std::string()); *out = self; return 1;
        }
        if (pre("?assign@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@ABV12@II@Z")) {
            const std::string v = s_read(args[0]);
            const uint32_t pos = args[1];
            s_set(self, pos < v.size() ? v.substr(pos, args[2]) : std::string());
            *out = self; return 1;
        }
        if (pre("?assign@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@PBDI@Z")) {
            s_set(self, cstr_read(args[0], args[1])); *out = self; return 1;
        }
        if (pre("?append@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@ID@Z")) {
            s_set(self, s_read(self) + std::string(args[0], (char)args[1]));
            *out = self; return 1;
        }
        if (pre("?erase@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@II@Z")) {
            std::string v = s_read(self);
            if (args[0] < v.size()) v.erase(args[0], args[1]);
            s_set(self, v); *out = self; return 1;
        }
        if (pre("?_Eos@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@AAEXI@Z")) {
            const uint32_t res = self ? x86_mem_read32(ctx, self + 12) : 0;
            const uint32_t n = args[0] > res ? res : args[0];
            const uint32_t p = s_ptr(self);
            if (p && x86_span_mapped(ctx, p + n, 1)) ctx->mem.base[p + n] = 0;
            if (self) x86_mem_write32(ctx, self + 8, n);
            *out = 0; return 1;
        }
        if (pre("?_Freeze@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@AAEXXZ")) {
            const uint32_t p = s_ptr(self);
            if (p && p != nullstr() && x86_span_mapped(ctx, p - 1, 1))
                ctx->mem.base[p - 1] = (uint8_t)255;
            *out = 0; return 1;
        }
        if (pre("?_Copy@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@AAEXI@Z")) {
            const uint32_t p = s_ptr(self);
            if (p && p != nullstr() && x86_span_mapped(ctx, p - 1, 1) &&
                ctx->mem.base[p - 1] != 255) {
                const std::string v = s_read(self);
                // Detach without freeing the shared buffer.
                x86_mem_write32(ctx, self + 4, nullstr());
                x86_mem_write32(ctx, self + 8, 0);
                x86_mem_write32(ctx, self + 12, 0);
                s_set(self, v);
            }
            *out = 0; return 1;
        }
        if (pre("?_Refcnt@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@AAEAAEPBD@Z")) {
            *out = args[0] ? args[0] - 1 : 0; return 1;
        }
        if (pre("?_Grow@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@AAE_NI_N@Z")) {
            const uint32_t res = self ? x86_mem_read32(ctx, self + 12) : 0;
            if ((args[0] <= res && !args[1]) || args[0] == res) { *out = 0; return 1; }
            const std::string v = s_read(self);
            const uint32_t n = args[0] < v.size() ? (uint32_t)v.size() : args[0];
            const uint32_t p = s_ptr(self);
            const uint32_t base = x86_guest_alloc(ctx, n + 2, 0);
            if (!base) { *out = 0; return 1; }
            ctx->mem.base[base] = (uint8_t)255;
            if (!v.empty()) memcpy(ctx->mem.base + base + 1, v.data(), v.size());
            ctx->mem.base[base + 1 + v.size()] = 0;
            if (p && p != nullstr() && x86_span_mapped(ctx, p - 1, 1) &&
                ctx->mem.base[p - 1] == 255)
                x86_guest_free(ctx, p - 1);
            x86_mem_write32(ctx, self + 4, base + 1);
            x86_mem_write32(ctx, self + 12, n);
            *out = 1; return 1;
        }
        if (pre("?max_size@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIXZ")) {
            *out = 0x7FFFFFFFu; return 1;
        }
        if (pre("?c_str@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEPBDXZ")) {
            *out = s_ptr(self); return 1;
        }
        if (pre("?size@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIXZ") ||
            pre("?length@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIXZ")) {
            *out = s_len(self); return 1;
        }
        if (pre("??8std@@YA_NABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@0@PBD@Z")) {
            *out = s_read(args[0]) == cstr_read(args[1], 0xFFFFFFFFu) ? 1u : 0u;
            return 1;
        }
        if (sym_eq(sym, "?_Xran@std@@YAXXZ") || sym_eq(sym, "?_Xlen@std@@YAXXZ")) {
            if (ctx->log) ctx->log("x86: msvcp60 _Xran/_Xlen (string bounds)");
            ctx->execution = X86_EXEC_GUEST_ERROR;
            ctx->running = 0;
            *out = 0; return 1;
        }
    }

    // Run 423: vccorlib110.dll (WinRT C++/CX runtime) -- ilomilo-plus imports
    // all 48 of these and returned code19 (x86_execution) with 0 presents.
    // Real semantics where the contract is known: the Heap pair allocates in
    // GUEST memory, the raise family never returns (the guest stops, like
    // msvcp60 _Xran), EventSource keeps a target list per source slot with
    // guest-memory arrays and guest-width tokens, and GetCmdArguments hands
    // back the wide argv the bridge already builds. The C++/CX ref-class field
    // layout is NOT modelled: the ctors record the instance in a side table
    // and return `this` without writing a guest field. Names telemetry cut at
    // 80 chars are prefix-matched so a variant tail still resolves.
    if (mod_eq(module, "vccorlib110")) {
        x86_crt_state& st = x86_crt_for(ctx);
        const uint32_t self = ctx->regs.ecx;
        const char* sym = symbol;
        auto pref = [&](const char* p) { return strncmp(sym, p, strlen(p)) == 0; };
        // The raise family never returns on Windows: log the kind (and HRESULT
        // for the COM form) and stop the guest honestly.
        auto raise_stop = [&](const char* kind, uint32_t hr, bool has_hr) {
            char line[160];
            if (has_hr)
                snprintf(line, sizeof(line), "x86: vccorlib110 %s(hr=0x%08x)", kind, hr);
            else
                snprintf(line, sizeof(line), "x86: vccorlib110 %s", kind);
            if (ctx->log) ctx->log(line);
            ctx->execution = X86_EXEC_GUEST_ERROR;
            ctx->running = 0;
            *out = 0;
        };
        static const struct { const char* sym; const char* kind; } k_raises[] = {
            {"?__abi_WinRTraiseAccessDeniedException@@YGXXZ", "__abi_WinRTraiseAccessDeniedException"},
            {"?__abi_WinRTraiseOutOfMemoryException@@YGXXZ", "__abi_WinRTraiseOutOfMemoryException"},
            {"?__abi_WinRTraiseNullReferenceException@@YGXXZ", "__abi_WinRTraiseNullReferenceException"},
            {"?__abi_WinRTraiseWrongThreadException@@YGXXZ", "__abi_WinRTraiseWrongThreadException"},
            {"?__abi_WinRTraiseOutOfBoundsException@@YGXXZ", "__abi_WinRTraiseOutOfBoundsException"},
            {"?__abi_WinRTraiseDisconnectedException@@YGXXZ", "__abi_WinRTraiseDisconnectedException"},
            {"?__abi_WinRTraiseNotImplementedException@@YGXXZ", "__abi_WinRTraiseNotImplementedException"},
            {"?__abi_WinRTraiseClassNotRegisteredException@@YGXXZ", "__abi_WinRTraiseClassNotRegisteredException"},
            {"?__abi_WinRTraiseInvalidCastException@@YGXXZ", "__abi_WinRTraiseInvalidCastException"},
            {"?__abi_WinRTraiseOperationCanceledException@@YGXXZ", "__abi_WinRTraiseOperationCanceledException"},
            {"?__abi_WinRTraiseChangedStateException@@YGXXZ", "__abi_WinRTraiseChangedStateException"},
            {"?__abi_WinRTraiseFailureException@@YGXXZ", "__abi_WinRTraiseFailureException"},
            {"?__abi_WinRTraiseInvalidArgumentException@@YGXXZ", "__abi_WinRTraiseInvalidArgumentException"},
            {"?__abi_WinRTraiseObjectDisposedException@@YGXXZ", "__abi_WinRTraiseObjectDisposedException"},
            {"?__abi_FailFast@@YGXXZ", "__abi_FailFast"},
        };
        for (const auto& r : k_raises) {
            if (!sym_eq(sym, r.sym)) continue;
            raise_stop(r.kind, 0, false);
            return 1;
        }
        if (sym_eq(sym, "?__abi_WinRTraiseCOMException@@YGXJ@Z")) {
            raise_stop("__abi_WinRTraiseCOMException", args[0], true);
            return 1;
        }

        // ---- guest heap ----------------------------------------------------
        if (sym_eq(sym, "?Allocate@Heap@Details@Platform@@SAPAXI@Z") ||
            sym_eq(sym, "?AllocateException@Heap@Details@Platform@@SAPAXI@Z")) {
            *out = x86_guest_alloc(ctx, args[0], 0);
            return 1;
        }
        if (sym_eq(sym, "?Free@Heap@Details@Platform@@SAXPAX@Z") ||
            sym_eq(sym, "?FreeException@Heap@Details@Platform@@SAXPAX@Z")) {
            if (args[0]) x86_guest_free(ctx, args[0]);
            *out = 0;
            return 1;
        }

        // ---- EventSource target lists --------------------------------------
        // Keyed by the source slot pointer the guest passes. The EventLock
        // argument is IGNORED: this bridge has no guest lock primitive, and a
        // single-threaded raise is the common case, so the guest mutex below
        // serialises the table instead.
        if (sym_eq(sym, "?EventSourceInitialize@Details@Platform@@YGXPAPAX@Z")) {
            std::lock_guard<std::mutex> lk(st.vccorlib_guard);
            st.vccorlib_events[args[0]] = x86_crt_state::vccorlib_source();
            *out = 0;
            return 1;
        }
        if (sym_eq(sym, "?EventSourceUninitialize@Details@Platform@@YGXPAPAX@Z")) {
            std::lock_guard<std::mutex> lk(st.vccorlib_guard);
            st.vccorlib_events.erase(args[0]);
            *out = 0;
            return 1;
        }
        if (pref("?EventSourceAdd@Details@Platform@@YG")) {
            // EventRegistrationToken is an 8-byte struct, so MSVC x86 returns
            // it in EDX:EAX and no hidden out pointer takes args[0].
            std::lock_guard<std::mutex> lk(st.vccorlib_guard);
            x86_crt_state::vccorlib_source& src = st.vccorlib_events[args[0]];
            const uint64_t token = ++st.vccorlib_next_token;  // unique, nonzero
            src.targets.push_back(args[1]);
            src.tokens.push_back(token);
            ctx->regs.edx = (uint32_t)(token >> 32);
            *out = (uint32_t)(token & 0xFFFFFFFFu);
            return 1;
        }
        if (pref("?EventSourceRemove@Details@Platform@@YG")) {
            const uint64_t token = ((uint64_t)args[3] << 32) | (uint64_t)args[2];
            std::lock_guard<std::mutex> lk(st.vccorlib_guard);
            auto it = st.vccorlib_events.find(args[0]);
            if (it != st.vccorlib_events.end()) {
                for (size_t i = 0; i < it->second.tokens.size(); ++i) {
                    if (it->second.tokens[i] != token) continue;
                    it->second.tokens.erase(it->second.tokens.begin() + (long)i);
                    it->second.targets.erase(it->second.targets.begin() + (long)i);
                    break;
                }
            }
            *out = 0;
            return 1;
        }
        if (sym_eq(sym, "?EventSourceGetTargetArraySize@Details@Platform@@YGIPAX@Z")) {
            std::lock_guard<std::mutex> lk(st.vccorlib_guard);
            auto it = st.vccorlib_events.find(args[0]);
            *out = it == st.vccorlib_events.end()
                       ? 0u : (uint32_t)it->second.targets.size();
            return 1;
        }
        if (sym_eq(sym, "?EventSourceGetTargetArray@Details@Platform@@YGPAXPAXPAUEventLock@12@@Z")) {
            std::lock_guard<std::mutex> lk(st.vccorlib_guard);
            auto it = st.vccorlib_events.find(args[0]);
            const uint32_t n = it == st.vccorlib_events.end()
                                   ? 0u : (uint32_t)it->second.targets.size();
            if (!n) {
                *out = 0;
                return 1;
            }
            // The guest reads targets through GUEST addresses, so the list is
            // copied into guest memory and kept until the next refresh.
            if (st.vccorlib_target_array_cap < n) {
                if (st.vccorlib_target_array_va)
                    x86_guest_free(ctx, st.vccorlib_target_array_va);
                st.vccorlib_target_array_va = x86_guest_alloc(ctx, n * 4u, 0);
                st.vccorlib_target_array_cap = st.vccorlib_target_array_va ? n : 0;
            }
            if (!st.vccorlib_target_array_va) {
                *out = 0;
                return 1;
            }
            for (uint32_t i = 0; i < n; ++i)
                x86_mem_write32(ctx, st.vccorlib_target_array_va + i * 4u,
                                it->second.targets[i]);
            *out = st.vccorlib_target_array_va;
            return 1;
        }
        if (sym_eq(sym, "?EventSourceGetTargetArrayEvent@Details@Platform@@YGPAXPAXI@Z")) {
            std::lock_guard<std::mutex> lk(st.vccorlib_guard);
            auto it = st.vccorlib_events.find(args[0]);
            *out = (it == st.vccorlib_events.end() ||
                    (size_t)args[1] >= it->second.targets.size())
                       ? 0u : it->second.targets[args[1]];
            return 1;
        }

        // ---- ref-class ctors --------------------------------------------
        // No guest field is written: the instance is recorded and `this`
        // returned (C++/CX ref-class layout is not established here).
        static const struct { const char* sym; uint32_t kind; } k_ctors[] = {
            {"??0Object@Platform@@Q$AAA@XZ", 1},
            {"??0Delegate@Platform@@Q$AAA@XZ", 2},
            {"??0FailureException@Platform@@Q$AAA@XZ", 3},
            {"??0OutOfMemoryException@Platform@@Q$AAA@XZ", 4},
            {"??0DisconnectedException@Platform@@Q$AAA@XZ", 5},
            {"??0ChangedStateException@Platform@@Q$AAA@XZ", 6},
            {"??0NullReferenceException@Platform@@Q$AAA@XZ", 7},
            {"??0OutOfBoundsException@Platform@@Q$AAA@XZ", 8},
        };
        for (const auto& c : k_ctors) {
            if (!sym_eq(sym, c.sym)) continue;
            std::lock_guard<std::mutex> lk(st.vccorlib_guard);
            if (self) st.vccorlib_instances[self] = c.kind;
            *out = self;
            return 1;
        }

        // ---- exception records ------------------------------------------
        if (sym_eq(sym, "?CreateException@Exception@Platform@@SAP$AAV12@H@Z") ||
            sym_eq(sym, "?ReCreateException@Exception@Platform@@SAP$AAV12@H@Z")) {
            // Side-table record in guest memory: an opaque token carrying the
            // HRESULT. No Platform::Exception field layout is assumed.
            const uint32_t rec = x86_guest_alloc(ctx, 8u, 1);
            if (rec) {
                x86_mem_write32(ctx, rec, args[0]);
                std::lock_guard<std::mutex> lk(st.vccorlib_guard);
                st.vccorlib_exceptions[rec] = args[0];
            }
            *out = rec;
            return 1;
        }
        if (sym_eq(sym, "?ReCreateFromException@Details@Platform@@YGJP$AAVException@2@@Z")) {
            std::lock_guard<std::mutex> lk(st.vccorlib_guard);
            auto it = st.vccorlib_exceptions.find(args[0]);
            if (it == st.vccorlib_exceptions.end()) {
                if (ctx->log)
                    ctx->log("x86: vccorlib110 ReCreateFromException on an "
                             "unknown record -> E_FAIL");
                *out = 0x80004005u;
                return 1;
            }
            *out = it->second;
            return 1;
        }

        // ---- casts -------------------------------------------------------
        // Platform::String is a ref-counted Platform::Object subclass; with no
        // String model here the cast is identity on the token.
        if (pref("?__abi_cast_String_to_Object@__abi_details@@YG")) {
            *out = args[0];
            return 1;
        }
        if (pref("?__abi_cast_Object_to_String@__abi_details@@YG")) {
            // (bool throw-if-not-string, Object^)
            if (!args[1] && args[0]) {
                raise_stop("__abi_cast_Object_to_String(null, throw)",
                           0x80004002u, true);
                return 1;
            }
            *out = args[1];
            return 1;
        }

        // ---- documented nulls --------------------------------------------
        if (sym_eq(sym, "?get@Message@Exception@Platform@@Q$AAAP$AAVString@3@XZ") ||
            sym_eq(sym, "?ToString@int32@default@@QAAP$AAVString@Platform@@XZ") ||
            sym_eq(sym, "?__abi_ObjectToString@__abi_details@@YGP$AAVString@Platform@@P$AAVObject@3@_N@Z")) {
            if (ctx->log)
                ctx->log("x86: vccorlib110 -> null Platform::String "
                         "(no String model in this bridge)");
            *out = 0;
            return 1;
        }
        if (sym_eq(sym, "?__abi_make_type_id@@YGP$AAVType@Platform@@ABU__abi_type_descriptor@@@Z")) {
            if (ctx->log)
                ctx->log("x86: vccorlib110 __abi_make_type_id -> null Type "
                         "(no C++/CX type model)");
            *out = 0;
            return 1;
        }
        if (sym_eq(sym, "?CreateValue@Details@Platform@@YGP$AAVObject@2@P$AAVType@2@PBX@Z")) {
            if (ctx->log)
                ctx->log("x86: vccorlib110 CreateValue -> null Object "
                         "(boxing unsupported)");
            *out = 0;
            return 1;
        }
        if (sym_eq(sym, "?GetIBoxVtable@Details@Platform@@YGPAXPAX@Z") ||
            sym_eq(sym, "?GetIBoxArrayVtable@Details@Platform@@YGPAXPAX@Z")) {
            if (ctx->log)
                ctx->log("x86: vccorlib110 IBox vtable -> null "
                         "(boxing unsupported)");
            *out = 0;
            return 1;
        }

        // ---- startup -----------------------------------------------------
        if (sym_eq(sym, "?GetCmdArguments@Details@Platform@@YAPAPA_WPAH@Z")) {
            // The lane already builds a wide argv for __wgetmainargs; hand the
            // guest that same list instead of inventing one.
            x86_crt_ensure_argv(ctx, st);
            if (args[0] && x86_span_mapped(ctx, args[0], 4))
                x86_mem_write32(ctx, args[0],
                                st.argc_va ? x86_mem_read32(ctx, st.argc_va) : 0u);
            *out = st.wargv_va;
            return 1;
        }
    }

    if (mod_eq(module, "msvcp80") || mod_eq(module, "msvcp90") ||
        mod_eq(module, "msvcp100")) {
        const uint32_t self = ctx->regs.ecx;
        auto str_init = [&](uint32_t src, uint32_t len) {
            if (len < 16) {
                if (len && src)
                    memcpy(ctx->mem.base + self, ctx->mem.base + src, len);
                ctx->mem.base[self + len] = 0;
                x86_mem_write32(ctx, self + 16, len);
                x86_mem_write32(ctx, self + 20, 15);
            } else {
                const uint32_t buf = x86_guest_alloc(ctx, len + 1, 0);
                if (buf && src)
                    memcpy(ctx->mem.base + buf, ctx->mem.base + src, len);
                if (buf) ctx->mem.base[buf + len] = 0;
                x86_mem_write32(ctx, self + 0, buf);
                x86_mem_write32(ctx, self + 16, len);
                x86_mem_write32(ctx, self + 20, len);
            }
        };
        if (sym_eq(symbol, "??0?$allocator@D@std@@QAE@ABV01@@Z")) {
            *out = self;
            return 1;
        }
        if (sym_eq(symbol, "?allocate@?$allocator@D@std@@QAEPADI@Z")) {
            *out = x86_guest_alloc(ctx, args[0] ? args[0] : 1u, 0);
            return 1;
        }
        if (sym_eq(symbol, "?deallocate@?$allocator@D@std@@QAEXPADI@Z")) {
            if (args[0]) x86_guest_free(ctx, args[0]);
            *out = 0;
            return 1;
        }
        if (sym_eq(symbol, "?max_size@?$allocator@D@std@@QBEIXZ")) {
            *out = 0x3FFFFFFFu;
            return 1;
        }
        if (sym_eq(symbol, "??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@PBD@Z")) {
            const uint32_t src = args[0];
            uint32_t len = 0;
            if (src)
                while (x86_span_mapped(ctx, src + len, 1) &&
                       ctx->mem.base[src + len])
                    ++len;
            str_init(src, len);
            *out = self;
            return 1;
        }
        if (sym_eq(symbol, "??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@ABV01@@Z")) {
            const uint32_t src = args[0];
            const uint32_t slen = src ? x86_mem_read32(ctx, src + 16) : 0;
            const uint32_t sres = src ? x86_mem_read32(ctx, src + 20) : 0;
            const uint32_t sptr =
                (sres < 16) ? src : (src ? x86_mem_read32(ctx, src) : 0);
            str_init(sptr, slen);
            *out = self;
            return 1;
        }
        if (sym_eq(symbol, "??1?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@XZ")) {
            if (self && x86_mem_read32(ctx, self + 20) >= 16) {
                const uint32_t p = x86_mem_read32(ctx, self);
                if (p) x86_guest_free(ctx, p);
            }
            *out = self;
            return 1;
        }
        if (sym_eq(symbol, "?c_str@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEPBDXZ")) {
            if (!self) {
                *out = 0;
                return 1;
            }
            *out = (x86_mem_read32(ctx, self + 20) < 16)
                       ? self
                       : x86_mem_read32(ctx, self);
            return 1;
        }
        // ---- Run 376: msvcp90 (VS2008) full string/iostream surface ----
        // Same 24-byte x86 basic_string layout as msvcp80 above. Telemetry:
        // novetus-windows-beta + Dont Starve Together (0.2.71.0).
        auto str_len = [&]() -> uint32_t {
            return self ? x86_mem_read32(ctx, self + 16) : 0;
        };
        auto str_ptr = [&](uint32_t s) -> uint32_t {
            if (!s) return 0;
            return x86_mem_read32(ctx, s + 20) < 16 ? s
                                                     : x86_mem_read32(ctx, s);
        };
        auto str_read = [&](uint32_t s) -> std::string {
            if (!s) return std::string();
            const uint32_t n = x86_mem_read32(ctx, s + 16);
            const uint32_t p = str_ptr(s);
            if (!p || !n || !x86_span_mapped(ctx, p, n)) return std::string();
            return std::string(reinterpret_cast<const char*>(ctx->mem.base + p), n);
        };
        auto cstr_read = [&](uint32_t p, uint32_t n) -> std::string {
            if (!p) return std::string();
            if (n == 0xFFFFFFFFu) {
                n = 0;
                while (x86_span_mapped(ctx, p + n, 1) && ctx->mem.base[p + n]) ++n;
            }
            if (!n || !x86_span_mapped(ctx, p, n)) return std::string();
            return std::string(reinterpret_cast<const char*>(ctx->mem.base + p), n);
        };
        auto str_write = [&](uint32_t s, const std::string& v, bool fresh = false) {
            if (!s) return;
            // fresh = return-by-value out slot: uninitialized, never free.
            if (!fresh && x86_mem_read32(ctx, s + 20) >= 16) {
                const uint32_t p = x86_mem_read32(ctx, s);
                if (p) x86_guest_free(ctx, p);
            }
            if (v.size() < 16) {
                if (!v.empty())
                    memcpy(ctx->mem.base + s, v.data(), v.size());
                ctx->mem.base[s + v.size()] = 0;
                x86_mem_write32(ctx, s + 16, (uint32_t)v.size());
                x86_mem_write32(ctx, s + 20, 15);
            } else {
                const uint32_t buf =
                    x86_guest_alloc(ctx, (uint32_t)v.size() + 1, 0);
                if (buf) {
                    memcpy(ctx->mem.base + buf, v.data(), v.size());
                    ctx->mem.base[buf + v.size()] = 0;
                }
                x86_mem_write32(ctx, s + 0, buf);
                x86_mem_write32(ctx, s + 16, (uint32_t)v.size());
                x86_mem_write32(ctx, s + 20, (uint32_t)v.size());
            }
        };
        const char* sym = symbol;
        auto pre = [&](const char* p) {
            return strncmp(sym, p, strlen(p)) == 0;
        };
        if (sym_eq(sym, "??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@XZ")) {
            str_write(self, std::string(), true);
            *out = self; return 1;
        }
        if (sym_eq(sym, "??4?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV01@ABV01@@Z") ||
            sym_eq(sym, "?assign@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@ABV12@@Z")) {
            if (args[0] != self) str_write(self, str_read(args[0]));
            *out = self; return 1;
        }
        if (sym_eq(sym, "??4?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV01@PBD@Z")) {
            str_write(self, cstr_read(args[0], 0xFFFFFFFFu));
            *out = self; return 1;
        }
        if (sym_eq(sym, "?assign@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@PBDI@Z")) {
            str_write(self, cstr_read(args[0], args[1]));
            *out = self; return 1;
        }
        if (sym_eq(sym, "??Y?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV01@ABV01@@Z") ||
            sym_eq(sym, "?append@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@ABV12@@Z")) {
            str_write(self, str_read(self) + str_read(args[0]));
            *out = self; return 1;
        }
        if (sym_eq(sym, "??Y?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV01@PBD@Z") ||
            sym_eq(sym, "?append@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@PBD@Z")) {
            str_write(self, str_read(self) + cstr_read(args[0], 0xFFFFFFFFu));
            *out = self; return 1;
        }
        if (sym_eq(sym, "?erase@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@II@Z")) {
            std::string v = str_read(self);
            if (args[0] < v.size()) v.erase(args[0], args[1]);
            str_write(self, v);
            *out = self; return 1;
        }
        if (sym_eq(sym, "?replace@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@IIPBD@Z")) {
            std::string v = str_read(self);
            const uint32_t off = args[0] <= v.size() ? args[0] : (uint32_t)v.size();
            v.replace(off, args[1], cstr_read(args[2], 0xFFFFFFFFu));
            str_write(self, v);
            *out = self; return 1;
        }
        if (sym_eq(sym, "?clear@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEXXZ")) {
            if (self) {
                const uint32_t p = str_ptr(self);
                if (p) ctx->mem.base[p] = 0;
                x86_mem_write32(ctx, self + 16, 0);
            }
            *out = 0; return 1;
        }
        if (sym_eq(sym, "?swap@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEXAAV12@@Z")) {
            const std::string a = str_read(self), b = str_read(args[0]);
            str_write(self, b);
            str_write(args[0], a);
            *out = 0; return 1;
        }
        if (sym_eq(sym, "?find@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIPBDII@Z")) {
            const std::string v = str_read(self);
            const std::string n = cstr_read(args[0], args[2]);
            const size_t pos = args[1] <= v.size() ? v.find(n, args[1])
                                                   : std::string::npos;
            *out = pos == std::string::npos ? 0xFFFFFFFFu : (uint32_t)pos;
            return 1;
        }
        if (sym_eq(sym, "?rfind@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIPBDII@Z")) {
            const std::string v = str_read(self);
            const std::string n = cstr_read(args[0], args[2]);
            const size_t pos = v.rfind(n, args[1]);
            *out = pos == std::string::npos ? 0xFFFFFFFFu : (uint32_t)pos;
            return 1;
        }
        if (sym_eq(sym, "?compare@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEHIIPBDI@Z")) {
            const std::string v = str_read(self).substr(
                args[0] <= str_len() ? args[0] : str_len(), args[1]);
            const int c = v.compare(cstr_read(args[2], args[3]));
            *out = (uint32_t)(c < 0 ? -1 : (c > 0 ? 1 : 0));
            return 1;
        }
        if (sym_eq(sym, "?compare@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEHIIABV12@@Z")) {
            const std::string v = str_read(self).substr(
                args[0] <= str_len() ? args[0] : str_len(), args[1]);
            const int c = v.compare(str_read(args[2]));
            *out = (uint32_t)(c < 0 ? -1 : (c > 0 ? 1 : 0));
            return 1;
        }
        if (sym_eq(sym, "?substr@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBE?AV12@II@Z")) {
            // thiscall return-by-value: hidden out ptr is args[0].
            const std::string v = str_read(self);
            const uint32_t off = args[1] <= v.size() ? args[1] : (uint32_t)v.size();
            str_write(args[0], v.substr(off, args[2]), true);
            *out = args[0]; return 1;
        }
        if (pre("??$?8DU?$char_traits@D@std@@")) {  // operator==
            // Two forms share the prefix: string/string and string/cstr.
            if (strstr(sym, "@PBD@Z")) {
                *out = str_read(args[0]) == cstr_read(args[1], 0xFFFFFFFFu)
                           ? 1u : 0u;
                return 1;
            }
            *out = str_read(args[0]) == str_read(args[1]) ? 1u : 0u;
            return 1;
        }
        if (pre("??$?MDU?$char_traits@D@std@@")) {  // operator<
            *out = str_read(args[0]) < str_read(args[1]) ? 1u : 0u;
            return 1;
        }
        if (pre("??$?HDU?$char_traits@D@std@@")) {  // operator+ (3 forms)
            // cdecl return-by-value: args[0]=out. Distinguish cstr forms by
            // the tail of the mangled name.
            std::string a, b;
            if (strstr(sym, "@PBDABV")) { a = cstr_read(args[1], 0xFFFFFFFFu); b = str_read(args[2]); }
            else if (strstr(sym, "@ABV10@PBD") || strstr(sym, "PBD@Z")) { a = str_read(args[1]); b = cstr_read(args[2], 0xFFFFFFFFu); }
            else { a = str_read(args[1]); b = str_read(args[2]); }
            str_write(args[0], a + b, true);
            *out = args[0]; return 1;
        }
        if (sym_eq(sym, "?compare@?$char_traits@D@std@@SAHPBD0I@Z")) {
            const std::string a = cstr_read(args[0], args[2]);
            const std::string b = cstr_read(args[1], args[2]);
            const int c = a.compare(b);
            *out = (uint32_t)(c < 0 ? -1 : (c > 0 ? 1 : 0));
            return 1;
        }
        if (sym_eq(sym, "?length@?$char_traits@D@std@@SAIPBD@Z")) {
            *out = (uint32_t)cstr_read(args[0], 0xFFFFFFFFu).size();
            return 1;
        }
        if (sym_eq(sym, "?eq_int_type@?$char_traits@D@std@@SA_NABH0@Z")) {
            *out = (args[0] && args[1] &&
                    x86_mem_read32(ctx, args[0]) == x86_mem_read32(ctx, args[1]))
                       ? 1u : 0u;
            return 1;
        }
        if (sym_eq(sym, "?eof@?$char_traits@D@std@@SAHXZ")) {
            *out = 0xFFFFFFFFu; return 1;
        }
        if (sym_eq(sym, "?_Xran@_String_base@std@@SAXXZ") ||
            sym_eq(sym, "?_Xlen@_String_base@std@@SAXXZ")) {
            // No guest EH to throw into: halt like the CRT terminate path.
            if (ctx->log) ctx->log("x86: msvcp90 _Xran/_Xlen (string bounds)");
            ctx->execution = X86_EXEC_GUEST_ERROR;
            ctx->running = 0;
            *out = 0; return 1;
        }
        if (sym_eq(sym, "?max@?$numeric_limits@K@std@@SAKXZ")) {
            *out = 0xFFFFFFFFu; return 1;
        }
        if (sym_eq(sym, "?epsilon@?$numeric_limits@M@std@@SAMXZ")) {
            const float eps = 1.19209290e-07f;
            memcpy(out, &eps, 4);
            return 1;
        }
        if (sym_eq(sym, "?_Lock@_Mutex@std@@QAEXXZ") ||
            sym_eq(sym, "?_Unlock@_Mutex@std@@QAEXXZ")) {
            x86_crt_state& st = x86_crt_for(ctx);
            std::shared_ptr<std::recursive_mutex> m;
            {
                std::lock_guard<std::mutex> lk(st.mtx_tbl_guard);
                auto& sp = st.guest_mtx[self];
                if (!sp) sp = std::make_shared<std::recursive_mutex>();
                m = sp;
            }
            if (sym[1] == '_') { /* both start ?_L / ?_U */ }
            if (strstr(sym, "_Unlock")) m->unlock(); else m->lock();
            *out = 0; return 1;
        }
        // ---- ostringstream / ostream / ios state ----
        x86_crt_state& st90 = x86_crt_for(ctx);
        if (sym_eq(sym, "??0?$basic_ostringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@H@Z")) {
            st90.msvcp90_oss[self] = x86_crt_state::msvcp90_ios{};
            *out = self; return 1;
        }
        if (sym_eq(sym, "??_D?$basic_ostringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEXXZ") ||
            sym_eq(sym, "??1?$basic_ostream@DU?$char_traits@D@std@@@std@@UAE@XZ") ||
            sym_eq(sym, "??1?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAE@XZ")) {
            st90.msvcp90_oss.erase(self);
            *out = self; return 1;
        }
        // ---- Run 377: msvcp100 (VS2010) iostream (Batman) ----
        // VS2010 streambuf counts are streamsize (i64) even on x86;
        // the _J spellings below are the Batman import set. Output
        // buffers host-side keyed by `this`, same as msvcp90 above.
        if (sym_eq(sym, "??0?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAE@XZ") ||
            sym_eq(sym, "??0?$basic_ios@DU?$char_traits@D@std@@@std@@IAE@XZ")) {
            st90.msvcp90_oss[self] = x86_crt_state::msvcp90_ios{};
            *out = self; return 1;
        }
        if (pre("??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QAE@PAV")) {
            auto& io = st90.msvcp90_oss[self];
            io.sb_va = args[0];
            *out = self; return 1;
        }
        if (sym_eq(sym, "??1?$basic_ios@DU?$char_traits@D@std@@@std@@UAE@XZ") ||
            sym_eq(sym, "??1?$basic_iostream@DU?$char_traits@D@std@@@std@@UAE@XZ")) {
            st90.msvcp90_oss.erase(self);
            *out = self; return 1;
        }
        if (sym_eq(sym, "?_Ios_base_dtor@ios_base@std@@CAXPAV12@@Z")) {
            st90.msvcp90_oss.erase(args[0]);
            *out = 0; return 1;
        }
        if (sym_eq(sym, "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@I@Z")) {
            char tmp[32];
            snprintf(tmp, sizeof(tmp), "%u", args[0]);
            st90.msvcp90_oss[self].buf += tmp;
            *out = self; return 1;
        }
        if (sym_eq(sym, "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@P6AAAV01@AAV01@@Z@Z")) {
            // Manipulator is guest code (endl/flush): the direct endl
            // import below is exact; via this path the manipulator
            // effect is dropped rather than jumping to a guest fn
            // pointer from the trap lane.
            *out = self; return 1;
        }
        if (sym_eq(sym, "?endl@std@@YAAAV?$basic_ostream@DU?$char_traits@D@std@@@1@AAV21@@Z")) {
            st90.msvcp90_oss[args[0]].buf += '\n';
            *out = args[0]; return 1;
        }
        if (sym_eq(sym, "?setg@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEXPAD00@Z")) {
            auto& io = st90.msvcp90_oss[self];
            io.gfirst = args[0]; io.gn = args[1]; io.glast = args[2];
            *out = 0; return 1;
        }
        if (sym_eq(sym, "?setp@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEXPAD0@Z")) {
            auto& io = st90.msvcp90_oss[self];
            io.pfirst = args[0]; io.pn = args[0]; io.plast = args[1];
            *out = 0; return 1;
        }
        if (sym_eq(sym, "?_Pninc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEPADXZ")) {
            auto& io = st90.msvcp90_oss[self];
            if (io.pn && io.pn < io.plast) { *out = io.pn++; return 1; }
            *out = 0; return 1;
        }
        if (sym_eq(sym, "?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAE_JPBD_J@Z") ||
            sym_eq(sym, "?xsputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE_JPBD_J@Z")) {
            const uint32_t n = args[1];  // i64 count, low word
            st90.msvcp90_oss[self].buf += cstr_read(args[0], n);
            ctx->regs.edx = 0;
            *out = n; return 1;
        }
        if (sym_eq(sym, "?xsgetn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE_JPAD_J@Z")) {
            auto& io = st90.msvcp90_oss[self];
            uint32_t want = args[1];
            uint32_t avail = (io.gn && io.glast > io.gn)
                                 ? io.glast - io.gn : 0;
            if (want > avail) want = avail;
            if (want && args[0] && x86_span_mapped(ctx, args[0], want) &&
                x86_span_mapped(ctx, io.gn, want)) {
                memcpy(ctx->mem.base + args[0], ctx->mem.base + io.gn, want);
                io.gn += want;
            } else {
                want = 0;
            }
            ctx->regs.edx = 0;
            *out = want; return 1;
        }
        if (sym_eq(sym, "?showmanyc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE_JXZ")) {
            auto& io = st90.msvcp90_oss[self];
            ctx->regs.edx = 0;
            *out = (io.gn && io.glast > io.gn) ? io.glast - io.gn : 0;
            return 1;
        }
        if (sym_eq(sym, "?setbuf@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEPAV12@PAD_J@Z")) {
            *out = self; return 1;
        }
        if (sym_eq(sym, "?_Lock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAEXXZ") ||
            sym_eq(sym, "?_Unlock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAEXXZ")) {
            *out = 0; return 1;
        }
        if (pre("?str@?$basic_ostringstream@")) {
            auto it = st90.msvcp90_oss.find(self);
            str_write(args[0], it == st90.msvcp90_oss.end() ? std::string()
                                                           : it->second.buf, true);
            *out = args[0]; return 1;
        }
        if (sym_eq(sym, "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@H@Z")) {
            char tmp[32];
            snprintf(tmp, sizeof(tmp), "%d", (int32_t)args[0]);
            st90.msvcp90_oss[self].buf += tmp;
            *out = self; return 1;
        }
        if (sym_eq(sym, "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@M@Z")) {
            float v; memcpy(&v, &args[0], 4);
            char tmp[64];
            snprintf(tmp, sizeof(tmp), "%g", (double)v);
            st90.msvcp90_oss[self].buf += tmp;
            *out = self; return 1;
        }
        if (sym_eq(sym, "??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@PBX@Z")) {
            char tmp[32];
            snprintf(tmp, sizeof(tmp), "%08X", args[0]);
            st90.msvcp90_oss[self].buf += tmp;
            *out = self; return 1;
        }
        if (pre("??$?6DU?$char_traits@D@std@@")) {  // operator<<(ostream,string)
            st90.msvcp90_oss[args[0]].buf += str_read(args[1]);
            *out = args[0]; return 1;
        }
        if (sym_eq(sym, "?flush@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV12@XZ") ||
            sym_eq(sym, "?_Osfx@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEXXZ")) {
            *out = self; return 1;
        }
        if (sym_eq(sym, "?seekp@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV12@V?$fpos@H@2@@Z")) {
            auto& buf = st90.msvcp90_oss[self].buf;
            const int64_t pos = (int64_t)((uint64_t)args[0] |
                                          ((uint64_t)args[1] << 32));
            if (pos >= 0 && (uint64_t)pos < buf.size()) buf.resize((size_t)pos);
            *out = self; return 1;
        }
        if (sym_eq(sym, "?tellp@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAE?AV?$fpos@H@2@XZ")) {
            auto it = st90.msvcp90_oss.find(self);
            const uint64_t pos = it == st90.msvcp90_oss.end()
                                     ? 0 : it->second.buf.size();
            if (args[0] && x86_span_mapped(ctx, args[0], 16)) {
                x86_mem_write32(ctx, args[0], (uint32_t)pos);
                x86_mem_write32(ctx, args[0] + 4, (uint32_t)(pos >> 32));
                x86_mem_write32(ctx, args[0] + 8, 0);
                x86_mem_write32(ctx, args[0] + 12, 0);
            }
            *out = args[0]; return 1;
        }
        if (sym_eq(sym, "?good@ios_base@std@@QBE_NXZ")) {
            auto it = st90.msvcp90_oss.find(self);
            *out = (it == st90.msvcp90_oss.end() || it->second.state == 0)
                       ? 1u : 0u;
            return 1;
        }
        if (sym_eq(sym, "?width@ios_base@std@@QBEHXZ")) {
            auto it = st90.msvcp90_oss.find(self);
            *out = it == st90.msvcp90_oss.end() ? 0 : (uint32_t)it->second.width;
            return 1;
        }
        if (sym_eq(sym, "?width@ios_base@std@@QAEHH@Z")) {
            auto& io = st90.msvcp90_oss[self];
            *out = (uint32_t)io.width;
            io.width = (int32_t)args[0];
            return 1;
        }
        if (sym_eq(sym, "?flags@ios_base@std@@QBEHXZ")) {
            auto it = st90.msvcp90_oss.find(self);
            *out = it == st90.msvcp90_oss.end() ? 0x201u
                                                : (uint32_t)it->second.flags;
            return 1;
        }
        if (sym_eq(sym, "?fill@?$basic_ios@DU?$char_traits@D@std@@@std@@QBEDXZ")) {
            *out = ' '; return 1;
        }
        if (pre("?rdbuf@?$basic_ios@")) { *out = self; return 1; }
        if (pre("?tie@?$basic_ios@")) { *out = 0; return 1; }
        if (sym_eq(sym, "?setstate@?$basic_ios@DU?$char_traits@D@std@@@std@@QAEXH_N@Z")) {
            st90.msvcp90_oss[self].state |= (int32_t)args[0];
            *out = 0; return 1;
        }
        if (sym_eq(sym, "?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHPBDH@Z") ||
            sym_eq(sym, "?xsputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHPBDH@Z")) {
            st90.msvcp90_oss[self].buf += cstr_read(args[0], args[1]);
            *out = args[1]; return 1;
        }
        if (sym_eq(sym, "?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHD@Z")) {
            st90.msvcp90_oss[self].buf += (char)args[0];
            *out = args[0] & 0xFFu; return 1;
        }
        if (sym_eq(sym, "?xsgetn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHPADH@Z") ||
            sym_eq(sym, "?_Xsgetn_s@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHPADIH@Z")) {
            *out = 0; return 1;  // output stringbuf: nothing to read
        }
        if (sym_eq(sym, "?showmanyc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHXZ") ||
            sym_eq(sym, "?sync@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHXZ")) {
            *out = 0; return 1;
        }
        if (sym_eq(sym, "?uflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHXZ")) {
            *out = 0xFFFFFFFFu; return 1;
        }
        if (sym_eq(sym, "?setbuf@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEPAV12@PADH@Z")) {
            *out = self; return 1;
        }
        if (sym_eq(sym, "?imbue@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEXABVlocale@2@@Z") ||
            sym_eq(sym, "?_Lock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEXXZ") ||
            sym_eq(sym, "?_Unlock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEXXZ")) {
            *out = 0; return 1;
        }
        // ---- Run 422: msvcp80 (VS2005) named import surface ----
        // GHWT_Definitive (PE32) stopped at x86_execution status=3 with 0
        // presents: 48 MSVCP80 imports had no handler, and the trap lane
        // honest-failed on the first one. The string layout is the 24-byte
        // form this block already uses (buf at +0, _Mysize +16, _Myres +20;
        // SSO holds 15 chars or 7 wchar_t), and the stream state is the same
        // side table keyed by the guest `this` as the msvcp90/100
        // precedents above. Telemetry cut 7 names at 80 chars (* in the
        // list): the full export form is registered, and the prefix forms
        // here also answer another instantiation of the same template.
        auto wstr_ptr = [&](uint32_t s) -> uint32_t {
            if (!s) return 0;
            return x86_mem_read32(ctx, s + 20) < 8 ? s
                                                    : x86_mem_read32(ctx, s);
        };
        auto wstr_len = [&](uint32_t s) -> uint32_t {
            return s ? x86_mem_read32(ctx, s + 16) : 0;
        };
        auto wstr_read = [&](uint32_t s) -> std::u16string {
            if (!s) return std::u16string();
            const uint32_t n = wstr_len(s), p = wstr_ptr(s);
            if (!p || !n || !x86_span_mapped(ctx, p, n * 2u))
                return std::u16string();
            std::u16string v(n, char16_t(0));
            memcpy(&v[0], ctx->mem.base + p, (size_t)n * 2u);
            return v;
        };
        auto wcstr_read = [&](uint32_t p) -> std::u16string {
            std::u16string v;
            while (p && x86_span_mapped(ctx, p + (uint32_t)v.size() * 2u, 2u)) {
                uint16_t c = 0;
                memcpy(&c, ctx->mem.base + p + v.size() * 2u, 2u);
                if (!c) break;
                v.push_back((char16_t)c);
            }
            return v;
        };
        auto wstr_write = [&](uint32_t s, const std::u16string& v,
                              bool fresh = false) {
            if (!s) return;
            if (!fresh && x86_mem_read32(ctx, s + 20) >= 8) {
                const uint32_t p = x86_mem_read32(ctx, s);
                if (p) x86_guest_free(ctx, p);
            }
            if (v.size() < 8) {
                if (!v.empty()) memcpy(ctx->mem.base + s, v.data(), v.size() * 2u);
                ctx->mem.base[s + v.size() * 2u] = 0;
                ctx->mem.base[s + v.size() * 2u + 1] = 0;
                x86_mem_write32(ctx, s + 16, (uint32_t)v.size());
                x86_mem_write32(ctx, s + 20, 7);
            } else {
                const uint32_t buf =
                    x86_guest_alloc(ctx, (uint32_t)v.size() * 2u + 2u, 0);
                if (buf) {
                    memcpy(ctx->mem.base + buf, v.data(), v.size() * 2u);
                    ctx->mem.base[buf + v.size() * 2u] = 0;
                    ctx->mem.base[buf + v.size() * 2u + 1] = 0;
                }
                x86_mem_write32(ctx, s + 0, buf);
                x86_mem_write32(ctx, s + 16, (uint32_t)v.size());
                x86_mem_write32(ctx, s + 20, (uint32_t)v.size());
            }
        };
        // Stream input arrives through the same side-table buffer the
        // insertion operators fill, so `oss << n; str()` then an
        // istringstream over that text really moves data.
        auto istream_consume_word = [&](uint32_t stream) -> std::string {
            auto& io = st90.msvcp90_oss[stream];
            size_t i = 0;
            while (i < io.buf.size() && isspace((unsigned char)io.buf[i])) ++i;
            const size_t start = i;
            while (i < io.buf.size() && !isspace((unsigned char)io.buf[i])) ++i;
            const std::string tok = io.buf.substr(start, i - start);
            io.buf.erase(0, i);
            if (tok.empty()) io.state |= 2;  // failbit
            return tok;
        };
        // -- basic_string<char> --
        if (sym_eq(sym, "?size@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIXZ")) {
            *out = str_len(); return 1;
        }
        if (sym_eq(sym, "??A?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEABDI@Z") ||
            sym_eq(sym, "??A?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAADI@Z")) {
            const uint32_t p = str_ptr(self);
            *out = (p && args[0] <= str_len() &&
                    x86_span_mapped(ctx, p + args[0], 1))
                       ? p + args[0] : 0;
            return 1;
        }
        if (sym_eq(sym, "??Y?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV01@D@Z")) {
            str_write(self, str_read(self) + std::string(1, (char)args[0]));
            *out = self; return 1;
        }
        if (sym_eq(sym, "?find@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIABV12@I@Z")) {
            const std::string v = str_read(self);
            const size_t pos = args[1] <= v.size() ? v.find(str_read(args[0]), args[1])
                                                   : std::string::npos;
            *out = pos == std::string::npos ? 0xFFFFFFFFu : (uint32_t)pos;
            return 1;
        }
        if (sym_eq(sym, "?find@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIPBDI@Z")) {
            const std::string v = str_read(self);
            const size_t pos = args[1] <= v.size()
                ? v.find(cstr_read(args[0], 0xFFFFFFFFu), args[1])
                : std::string::npos;
            *out = pos == std::string::npos ? 0xFFFFFFFFu : (uint32_t)pos;
            return 1;
        }
        if (sym_eq(sym, "?rfind@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIDI@Z")) {
            const std::string v = str_read(self);
            const size_t pos = v.rfind((char)args[0],
                args[1] == 0xFFFFFFFFu ? std::string::npos : args[1]);
            *out = pos == std::string::npos ? 0xFFFFFFFFu : (uint32_t)pos;
            return 1;
        }
        if (sym_eq(sym, "?resize@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEXI@Z")) {
            std::string v = str_read(self);
            v.resize(args[0], '\0');  // grow fills with value_type()
            str_write(self, v);
            *out = 0; return 1;
        }
        // -- basic_ios / istream extraction --
        if (sym_eq(sym, "?clear@?$basic_ios@DU?$char_traits@D@std@@@std@@QAEXH_N@Z")) {
            // clear(state): rdstate() == state (0 also clears eofbit).
            st90.msvcp90_oss[self].state = (int32_t)args[0];
            *out = 0; return 1;
        }
        if (sym_eq(sym, "??Bios_base@std@@QBEPAXXZ")) {
            // operator void*(): null once failbit or badbit is set.
            auto it = st90.msvcp90_oss.find(self);
            *out = (it == st90.msvcp90_oss.end() || (it->second.state & 6) == 0)
                       ? self : 0;
            return 1;
        }
        if (sym_eq(sym, "??0?$basic_istringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@H@Z")) {
            st90.msvcp90_oss[self] = x86_crt_state::msvcp90_ios{};
            *out = self; return 1;
        }
        if (sym_eq(sym, "??_D?$basic_istringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEXXZ")) {
            st90.msvcp90_oss.erase(self);
            *out = self; return 1;
        }
        if (sym_eq(sym, "?str@?$basic_istringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEXABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@2@@Z")) {
            auto& io = st90.msvcp90_oss[self];
            io.buf = str_read(args[0]);
            io.state = 0;  // str() also clears the stream state
            io.gfirst = io.gn = io.glast = 0;
            *out = 0; return 1;
        }
        if (sym_eq(sym, "??5?$basic_istream@DU?$char_traits@D@std@@@std@@QAEAAV01@AAH@Z")) {
            const std::string tok = istream_consume_word(self);
            int32_t value = 0;
            bool ok = !tok.empty();
            size_t i = 0;
            bool neg = false;
            if (ok && (tok[0] == '+' || tok[0] == '-')) { neg = tok[0] == '-'; i = 1; }
            if (ok && i >= tok.size()) ok = false;
            for (size_t k = i; ok && k < tok.size(); ++k) {
                if (tok[k] < '0' || tok[k] > '9') { ok = false; break; }
                value = value * 10 + (tok[k] - '0');
            }
            if (!ok) {
                st90.msvcp90_oss[self].state |= 2;  // failbit: nothing taken
                *out = self; return 1;
            }
            if (args[0]) x86_mem_write32(ctx, args[0], (uint32_t)(neg ? -value : value));
            *out = self; return 1;
        }
        if (pre("??$?5DU?$char_traits@D@std@@")) {  // operator>>(istream,string)
            const std::string tok = istream_consume_word(args[0]);
            if (tok.empty()) st90.msvcp90_oss[args[0]].state |= 2;
            else str_write(args[1], tok);
            *out = args[0]; return 1;
        }
        // -- basic_string<wchar_t> (VS2005 x86 layout: 24 bytes, 7-element SSO) --
        if (sym_eq(sym, "??0?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE@PB_W@Z")) {
            wstr_write(self, wcstr_read(args[0]), true);
            *out = self; return 1;
        }
        if (sym_eq(sym, "??0?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE@ABV01@@Z") ||
            sym_eq(sym, "??4?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAEAAV01@ABV01@@Z")) {
            if (args[0] != self) wstr_write(self, wstr_read(args[0]));
            *out = self; return 1;
        }
        if (sym_eq(sym, "?_Myptr@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@IAEPA_WXZ")) {
            *out = wstr_ptr(self); return 1;
        }
        if (sym_eq(sym, "?swap@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAEXAAV12@@Z")) {
            const std::u16string a = wstr_read(self), b = wstr_read(args[0]);
            wstr_write(self, b);
            wstr_write(args[0], a);
            *out = 0; return 1;
        }
        if (sym_eq(sym, "?erase@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAEAAV12@II@Z")) {
            std::u16string v = wstr_read(self);
            if (args[0] < v.size()) v.erase(args[0], args[1]);
            wstr_write(self, v);
            *out = self; return 1;
        }
        if (sym_eq(sym, "?substr@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QBE?AV12@II@Z")) {
            // thiscall return-by-value: hidden out ptr is args[0].
            const std::u16string v = wstr_read(self);
            const uint32_t off = args[1] <= v.size() ? args[1] : (uint32_t)v.size();
            wstr_write(args[0], v.substr(off, args[2]), true);
            *out = args[0]; return 1;
        }
        if (sym_eq(sym, "?find@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QBEIABV12@I@Z")) {
            const std::u16string v = wstr_read(self);
            const size_t pos = args[1] <= v.size() ? v.find(wstr_read(args[0]), args[1])
                                                   : std::u16string::npos;
            *out = pos == std::u16string::npos ? 0xFFFFFFFFu : (uint32_t)pos;
            return 1;
        }
        if (sym_eq(sym, "?find@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QBEIPB_WI@Z")) {
            const std::u16string v = wstr_read(self);
            const size_t pos = args[1] <= v.size()
                ? v.find(wcstr_read(args[0]), args[1])
                : std::u16string::npos;
            *out = pos == std::u16string::npos ? 0xFFFFFFFFu : (uint32_t)pos;
            return 1;
        }
        if (pre("??$?8_WU?$char_traits@_W@std@@")) {  // wchar operator==
            *out = wstr_read(args[0]) == wstr_read(args[1]) ? 1u : 0u;
            return 1;
        }
        if (sym_eq(sym, "?begin@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE?AV?$_String_iterator@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@2@XZ") ||
            sym_eq(sym, "?end@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE?AV?$_String_iterator@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@2@XZ")) {
            // _String_iterator holds one pointer on x86; begin() is _Myptr(),
            // end() is _Myptr() + size().
            const uint32_t p = wstr_ptr(self);
            const uint32_t it = strstr(sym, "?end@") ? p + wstr_len(self) * 2u : p;
            if (args[0] && x86_span_mapped(ctx, args[0], 4))
                x86_mem_write32(ctx, args[0], it);
            *out = args[0]; return 1;
        }
    }

    if (is_msvcp || is_vcrt || symbol[0] == '?') {
        if (sym_eq(symbol, "?uncaught_exception@std@@YA_NXZ")) { *out = 0; return 1; }
        *out = 0;
        return 1;
    }

    return 0;
}

static int x86_special_shlwapi_and_cef(x86_context* ctx, const char* module,
                                       const char* symbol, const uint32_t* args,
                                       uint32_t* out) {
    if (!symbol) return 0;
    if (mod_eq(module, "shlwapi") &&
        (sym_eq(symbol, "StrFormatKBSizeA") || sym_eq(symbol, "StrFormatKBSizeW"))) {
        uint64_t qdw = (uint64_t)args[0] | ((uint64_t)args[1] << 32);
        uint32_t buf_va = args[2], cch = args[3];
        if (buf_va && cch && ctx->mem.base && x86_span_mapped(ctx, buf_va, 1)) {
            uint64_t kb = (qdw == 0) ? 0ULL : ((qdw + 1023ULL) / 1024ULL);
            char raw[32], fmt[48], final_buf[64];
            snprintf(raw, sizeof(raw), "%llu", (unsigned long long)kb);
            size_t len = strlen(raw), pos = 0;
            for (size_t i = 0; i < len && pos + 2 < sizeof(fmt); ++i) {
                if (i > 0 && ((len - i) % 3) == 0) fmt[pos++] = ',';
                fmt[pos++] = raw[i];
            }
            snprintf(final_buf, sizeof(final_buf), "%.*s KB", (int)pos, fmt);
            if (sym_eq(symbol, "StrFormatKBSizeA")) {
                size_t cp = strlen(final_buf);
                if (cp + 1 > cch) cp = cch - 1;
                memcpy(ctx->mem.base + buf_va, final_buf, cp);
                x86_mem_write8(ctx, buf_va + (uint32_t)cp, 0);
            } else {
                uint32_t k = 0;
                for (; final_buf[k] && k + 1 < cch; ++k)
                    x86_mem_write16(ctx, buf_va + k * 2u, (uint8_t)final_buf[k]);
                x86_mem_write16(ctx, buf_va + k * 2u, 0);
            }
        }
        *out = buf_va;
        return 1;
    }
    if (mod_eq(module, "libcef")) {
        // Handle 32-bit cef_string_utf16_t/utf8_t {str32, len32, dtor32} safely in guest RAM.
        if (sym_eq(symbol, "cef_execute_process")) { *out = (uint32_t)-1; return 1; }
        if (sym_eq(symbol, "cef_log")) { *out = 0; return 1; }
        if (sym_eq(symbol, "cef_api_hash")) {
            static const char kHash[] = "cef_tiramisu_pe32";
            uint32_t va = x86_guest_alloc(ctx, sizeof(kHash), 1);
            if (va) memcpy(ctx->mem.base + va, kHash, sizeof(kHash));
            *out = va;
            return 1;
        }
        if (sym_eq(symbol, "cef_string_utf16_clear") || sym_eq(symbol, "cef_string_utf8_clear")) {
            if (args[0] && x86_span_mapped(ctx, args[0], 12)) {
                uint32_t p = x86_mem_read32(ctx, args[0]);
                if (p && x86_mem_read32(ctx, args[0] + 8u) == 0xCEFD702u)
                    x86_guest_free(ctx, p);
                x86_mem_write32(ctx, args[0] + 0u, 0);
                x86_mem_write32(ctx, args[0] + 4u, 0);
                x86_mem_write32(ctx, args[0] + 8u, 0);
            }
            *out = 0;
            return 1;
        }
        if (sym_eq(symbol, "cef_string_userfree_utf16_free")) {
            if (args[0] && x86_span_mapped(ctx, args[0], 12)) {
                uint32_t p = x86_mem_read32(ctx, args[0]);
                if (p && x86_mem_read32(ctx, args[0] + 8u) == 0xCEFD702u)
                    x86_guest_free(ctx, p);
                x86_guest_free(ctx, args[0]);
            }
            *out = 0;
            return 1;
        }
        if (sym_eq(symbol, "cef_string_utf16_set") && args[2] && x86_span_mapped(ctx, args[2], 12)) {
            uint32_t oldp = x86_mem_read32(ctx, args[2]);
            if (oldp && x86_mem_read32(ctx, args[2] + 8u) == 0xCEFD702u) x86_guest_free(ctx, oldp);
            uint32_t src = args[0], len = args[1], cp = args[3];
            if (!src || !len) {
                x86_mem_write32(ctx, args[2], 0);
                x86_mem_write32(ctx, args[2] + 4u, 0);
                x86_mem_write32(ctx, args[2] + 8u, 0);
            } else if (cp) {
                uint32_t nb = x86_guest_alloc(ctx, (len + 1u) * 2u, 1);
                if (nb && x86_span_mapped(ctx, src, len * 2u))
                    memcpy(ctx->mem.base + nb, ctx->mem.base + src, len * 2u);
                x86_mem_write32(ctx, args[2], nb);
                x86_mem_write32(ctx, args[2] + 4u, nb ? len : 0u);
                x86_mem_write32(ctx, args[2] + 8u, 0xCEFD702u);
            } else {
                x86_mem_write32(ctx, args[2], src);
                x86_mem_write32(ctx, args[2] + 4u, len);
                x86_mem_write32(ctx, args[2] + 8u, 0);
            }
            *out = 1;
            return 1;
        }
        if (sym_eq(symbol, "cef_string_utf8_to_utf16") && args[2] && x86_span_mapped(ctx, args[2], 12)) {
            uint32_t src = args[0], len = args[1];
            uint32_t nb = (src && len) ? x86_guest_alloc(ctx, (len + 1u) * 2u, 1) : 0u;
            if (nb && x86_span_mapped(ctx, src, len)) {
                for (uint32_t i = 0; i < len; ++i)
                    x86_mem_write16(ctx, nb + i * 2u, x86_mem_read8(ctx, src + i));
            }
            x86_mem_write32(ctx, args[2], nb);
            x86_mem_write32(ctx, args[2] + 4u, nb ? len : 0u);
            x86_mem_write32(ctx, args[2] + 8u, nb ? 0xCEFD702u : 0u);
            *out = 1;
            return 1;
        }
        if (sym_eq(symbol, "cef_string_utf16_to_utf8") && args[2] && x86_span_mapped(ctx, args[2], 12)) {
            uint32_t src = args[0], len = args[1];
            uint32_t nb = (src && len) ? x86_guest_alloc(ctx, len + 1u, 1) : 0u;
            if (nb && x86_span_mapped(ctx, src, len * 2u)) {
                for (uint32_t i = 0; i < len; ++i) {
                    uint16_t w = x86_mem_read16(ctx, src + i * 2u);
                    x86_mem_write8(ctx, nb + i, w < 0x80 ? (uint8_t)w : '?');
                }
            }
            x86_mem_write32(ctx, args[2], nb);
            x86_mem_write32(ctx, args[2] + 4u, nb ? len : 0u);
            x86_mem_write32(ctx, args[2] + 8u, nb ? 0xCEFD702u : 0u);
            *out = 1;
            return 1;
        }
        if (sym_eq(symbol, "cef_string_utf16_cmp")) {
            uint32_t a = args[0], b = args[1];
            uint32_t la = (a && x86_span_mapped(ctx, a, 8)) ? x86_mem_read32(ctx, a + 4u) : 0u;
            uint32_t lb = (b && x86_span_mapped(ctx, b, 8)) ? x86_mem_read32(ctx, b + 4u) : 0u;
            uint32_t sa = la ? x86_mem_read32(ctx, a) : 0u;
            uint32_t sb = lb ? x86_mem_read32(ctx, b) : 0u;
            uint32_t m = la < lb ? la : lb;
            for (uint32_t i = 0; i < m; ++i) {
                uint16_t ca = x86_mem_read16(ctx, sa + i * 2u);
                uint16_t cb = x86_mem_read16(ctx, sb + i * 2u);
                if (ca != cb) { *out = (ca < cb) ? (uint32_t)-1 : 1u; return 1; }
            }
            *out = (la < lb) ? (uint32_t)-1 : (la > lb ? 1u : 0u);
            return 1;
        }
        *out = 0;
        return 1;
    }
    return 0;
}

// Per-thread state the guest expects to be local, not host-global.
#include "x86_crt_fileio.inc"
#include "x86_legacy.inc"
#include "x86_vcomp.inc"
#include "x86_msvcp140.inc"
#include "x86_mfc.inc"

static u32 x86_acmdln_data(x86_context* ctx) {
    u32 result=0, args[16]{};
    x86_special_crt_cpp_and_seh(ctx,"msvcr100","__p__acmdln",args,&result);
    return result;
}
static u32 x86_daylight_data(x86_context* ctx) {
    x86_crt_state& st = x86_crt_for(ctx);
    if (!st.daylight_va) {
        st.daylight_va = x86_guest_alloc(ctx, 4u, 1);
        if (st.daylight_va) x86_mem_write32(ctx, st.daylight_va, (uint32_t)trt_crt_daylight());
    }
    return st.daylight_va;
}
static u32 x86_timezone_data(x86_context* ctx) {
    x86_crt_state& st = x86_crt_for(ctx);
    if (!st.timezone_va) {
        st.timezone_va = x86_guest_alloc(ctx, 4u, 1);
        if (st.timezone_va) x86_mem_write32(ctx, st.timezone_va, (uint32_t)trt_crt_timezone());
    }
    return st.timezone_va;
}

// Patch PE32 IAT trap sentinels for supported CRT data with guest VAs.
// Unlike function imports, these are dereferenced, never called.
// Guarded with image-bounds + x86_span_mapped; idempotent and never clobbers
// a non-trap slot.
void x86_patch_pe32_data_imports(x86_context* ctx, uint32_t img_guest_va, uint32_t img_size) {
    if (!ctx || !ctx->mem.base || !img_guest_va || img_size < sizeof(trt_dos_header)) return;
    if (uint64_t(img_guest_va) + img_size > 0x100000000ull) return;

    auto span_ok = [&](uint32_t rva, uint32_t bytes) -> bool {
        if (bytes == 0 || rva > img_size || bytes > img_size - rva) return false;
        return x86_span_mapped(ctx, img_guest_va + rva, bytes) != 0;
    };
    auto read_guest_cstr = [&](uint32_t rva, char* out, size_t cap) -> bool {
        if (!out || cap == 0) return false;
        for (size_t i = 0; i + 1 < cap; ++i) {
            if (i > img_size || rva > img_size - static_cast<uint32_t>(i)) return false;
            const uint32_t cur_rva = rva + static_cast<uint32_t>(i);
            if (!span_ok(cur_rva, 1u)) return false;
            const char ch = static_cast<char>(x86_mem_read8(ctx, img_guest_va + cur_rva));
            out[i] = ch;
            if (ch == '\0') return true;
        }
        out[cap - 1] = '\0';
        return false;
    };

    if (!span_ok(0u, sizeof(trt_dos_header))) return;
    trt_dos_header dos{};
    memcpy(&dos, ctx->mem.base + img_guest_va, sizeof(dos));
    if (dos.e_magic != 0x5A4Du) return;

    const uint32_t nt_rva = dos.e_lfanew;
    if (!span_ok(nt_rva, 4u + sizeof(trt_file_header))) return;
    uint32_t pe_sig = 0;
    memcpy(&pe_sig, ctx->mem.base + img_guest_va + nt_rva, 4);
    if (pe_sig != 0x00004550u) return;

    trt_file_header fh{};
    memcpy(&fh, ctx->mem.base + img_guest_va + nt_rva + 4u, sizeof(fh));
    if (fh.machine != TRT_PE_MACHINE_I386) return;

    const uint32_t min_opt = TRT_PE32_OPT_DIRS_OFF +
                             (TRT_PE_DIR_IMPORT + 1u) * static_cast<uint32_t>(sizeof(trt_data_directory));
    if (fh.size_of_optional_header < min_opt) return;
    const uint32_t opt_rva = nt_rva + 24u;
    if (!span_ok(opt_rva, fh.size_of_optional_header)) return;

    uint16_t opt_magic = 0;
    memcpy(&opt_magic, ctx->mem.base + img_guest_va + opt_rva, sizeof(opt_magic));
    if (opt_magic != TRT_PE_OPT32_MAGIC) return;

    uint32_t num_dirs = 0;
    memcpy(&num_dirs, ctx->mem.base + img_guest_va + opt_rva + 92u, sizeof(num_dirs));
    if (num_dirs <= TRT_PE_DIR_IMPORT) return;

    const trt_data_directory* dirs = trt_pe_directories(ctx->mem.base + img_guest_va + opt_rva, opt_magic);
    const uint32_t imp_rva = dirs[TRT_PE_DIR_IMPORT].virtual_address;
    const uint32_t imp_sz = dirs[TRT_PE_DIR_IMPORT].size;
    if (!imp_rva || imp_sz < sizeof(trt_import_descriptor)) return;

    for (uint32_t d = 0; d <= imp_sz - sizeof(trt_import_descriptor);
         d += static_cast<uint32_t>(sizeof(trt_import_descriptor))) {
        if (!span_ok(imp_rva + d, sizeof(trt_import_descriptor))) break;
        trt_import_descriptor desc{};
        memcpy(&desc, ctx->mem.base + img_guest_va + imp_rva + d, sizeof(desc));
        if (!desc.first_thunk && !desc.name) break;
        if (!desc.first_thunk || !desc.name) continue;

        char mod_name[256];
        if (!read_guest_cstr(desc.name, mod_name, sizeof(mod_name))) continue;
        const bool legacy_crt = mod_eq(mod_name, "msvcrt");
        if (!legacy_crt && !mod_eq(mod_name,"msvcr100") &&
            strcasecmp(mod_name, "msvcp120.dll") != 0 &&
            strcasecmp(mod_name, "msvcp120") != 0 &&
            !mod_eq(mod_name, "msvcp140") &&
            !mod_eq(mod_name, "msvcp140_app") &&
            // Run 422: msvcp80/90/100 basic_string::npos is data too.
            !mod_eq(mod_name, "msvcp80") &&
            !mod_eq(mod_name, "msvcp90") &&
            !mod_eq(mod_name, "msvcp100")) continue;

        for (uint32_t off = 0;; off += 4u) {
            if (off > img_size) break;
            if (!span_ok(desc.first_thunk + off, 4u)) break;
            const uint32_t iat = x86_mem_read32(ctx, img_guest_va + desc.first_thunk + off);

            char sym_name[512];
            if (desc.original_first_thunk) {
                if (!span_ok(desc.original_first_thunk + off, 4u)) break;
                const uint32_t ilt = x86_mem_read32(ctx, img_guest_va + desc.original_first_thunk + off);
                if (ilt == 0) break;
                if (ilt & 0x80000000u) continue;
                if (!trt_pe32_is_trap(iat)) continue;
                const uint32_t ibn_rva = ilt & 0x7fffffffu;
                if (!span_ok(ibn_rva, 2u)) continue;
                if (!read_guest_cstr(ibn_rva + 2u, sym_name, sizeof(sym_name))) continue;
            } else {
                if (iat == 0) break;
                if (!trt_pe32_is_trap(iat)) continue;
                u16 ord = 0;
                const int trap_idx = static_cast<int>((iat - TRT_PE32_TRAP_BASE) >> 2);
                if (trt_pe32_trap_info(trap_idx, nullptr, 0, sym_name, sizeof(sym_name), &ord, nullptr) != 0)
                    continue;
                if (ord != 0 || sym_name[0] == '\0') continue;
            }

            const uint32_t data_va = mod_eq(mod_name,"msvcr100")
                ? (sym_eq(sym_name,"_acmdln") ? x86_acmdln_data(ctx) : 0u)
                : legacy_crt
                ? (sym_eq(sym_name, "_iob") ? x86_crt_standard_iob(ctx)
                   : sym_eq(sym_name, "_acmdln") ? x86_acmdln_data(ctx)
                   : sym_eq(sym_name, "_daylight") ? x86_daylight_data(ctx)
                   : sym_eq(sym_name, "_timezone") ? x86_timezone_data(ctx) : 0u)
                : x86_resolve_msvcp_data_export(ctx, mod_name, sym_name);
            if (data_va != 0) {
                x86_mem_write32(ctx, img_guest_va + desc.first_thunk + off, data_va);
            }
        }
    }
}

static bool x86_gl_get_proc(x86_context* ctx, const char* module, const char* symbol,
                            u32 name_va, u32* out) {
    if (!mod_eq(module, "opengl32") || !sym_eq(symbol, "wglGetProcAddress")) return false;
    *out = 0;
    if (!name_va) return true;

    // Trap symbols have 128 bytes of storage. Reject an incomplete name.
    char name[128];
    for (u32 i = 0; i < sizeof(name); ++i) {
        const u64 address = u64(name_va) + i;
        if (address > UINT32_MAX || !x86_nt_span(ctx, u32(address), 1)) break;
        name[i] = char(x86_mem_read8(ctx, u32(address)));
        if (name[i]) continue;
        if (lookup_arg_count(module, name) < 0) break;
        if (void* fn = trt_gl_find_proc(name))
            *out = trt_pe32_bind_dynamic("opengl32.dll", name, 0, fn);
        break;
    }
    return true;
}

static int special_import(x86_context* ctx, const char* module, const char* symbol,
                          const uint32_t* args, uint32_t* out) {
    // The 32-bit guest needs its OWN runtime loader and allocator semantics;
    // both are answered before any 64-bit bridge sees the call.
    if (x86_create_process(ctx, module, symbol, args, out)) return 1;
    if (x86_gl_get_proc(ctx, module, symbol, args[0], out)) return 1;
    if (x86_guest_string_copy(ctx, module, symbol, args, out)) return 1;
    if (x86_pe32_runtime(ctx, module, symbol, args, out)) return 1;
    if (x86_special_msvcp140(ctx, module, symbol, args, out)) return 1;
    if (x86_special_mfc_atl(ctx, module, symbol, args, out)) return 1;
    if (x86_special_crt_cpp_and_seh(ctx, module, symbol, args, out)) return 1;
    if (x86_vcomp_serial(ctx,module,symbol,args,out)) return 1;
    if (x86_legacy_extra(ctx, module, symbol, args, out)) return 1;
    if (x86_special_crt_fileio(ctx, module, symbol, args, out)) return 1;
    if (x86_special_shlwapi_and_cef(ctx, module, symbol, args, out)) return 1;
    if ((sym_eq(symbol, "GetLastError") || sym_eq(symbol, "SetLastError")) &&
        (x86_kernel_module(module) || mod_eq(module, "msvcrt"))) {
        if (sym_eq(symbol, "GetLastError")) *out = (u32)ctx->last_error;
        else { ctx->last_error = (int)args[0]; *out = 0; }
        return 1;
    }
    if (mod_eq(module, "kernel32") || mod_eq(module, "msvcrt")) {
        if (sym_eq(symbol, "TlsAlloc")) {
            for (int i = 0; i < 64; i++) {
                if (!ctx->regs.tls_used[i]) { ctx->regs.tls_used[i] = 1; *out = (uint32_t)i; return 1; }
            }
            ctx->last_error = 0x5AA; // ERROR_NO_MORE_ITEMS-ish
            *out = 0xFFFFFFFFu;
            return 1;
        }
        if (sym_eq(symbol, "TlsFree")) {
            uint32_t i = args[0];
            if (i < 64) { ctx->regs.tls_used[i] = 0; ctx->regs.tls_slot[i] = 0; *out = 1; }
            else *out = 0;
            return 1;
        }
        if (sym_eq(symbol, "TlsGetValue")) {
            uint32_t i = args[0];
            *out = (i < 64) ? ctx->regs.tls_slot[i] : 0;
            return 1;
        }
        if (sym_eq(symbol, "TlsSetValue")) {
            uint32_t i = args[0];
            if (i < 64) { ctx->regs.tls_slot[i] = args[1]; *out = 1; }
            else { ctx->last_error = 87; *out = 0; }
            return 1;
        }
        // Interlocked*: the guest is single-threaded here, so a plain RMW is
        // equivalent to the atomic form.
        if (symbol[0] == 'I' && ctx->mem.base) {
            uint32_t* p = (uint32_t*)(void*)(ctx->mem.base + args[0]);
            if (sym_eq(symbol, "InterlockedIncrement")) { *out = ++*p; return 1; }
            if (sym_eq(symbol, "InterlockedDecrement")) { *out = --*p; return 1; }
            if (sym_eq(symbol, "InterlockedExchange")) { uint32_t o = *p; *p = args[1]; *out = o; return 1; }
            if (sym_eq(symbol, "InterlockedExchangeAdd")) { uint32_t o = *p; *p += args[1]; *out = o; return 1; }
            if (sym_eq(symbol, "InterlockedAdd")) { *p += args[1]; *out = *p; return 1; }
            if (sym_eq(symbol, "InterlockedCompareExchange")) {
                uint32_t o = *p;
                if (o == args[2]) *p = args[1];
                *out = o;
                return 1;
            }
            if (sym_eq(symbol, "InterlockedOr")) { uint32_t o = *p; *p |= args[1]; *out = o; return 1; }
            if (sym_eq(symbol, "InterlockedAnd")) { uint32_t o = *p; *p &= args[1]; *out = o; return 1; }
            if (sym_eq(symbol, "InterlockedXor")) { uint32_t o = *p; *p ^= args[1]; *out = o; return 1; }
        }
    }
    if (mod_eq(module, "steam_api") || mod_eq(module, "steam_api64")) {
        if (sym_eq(symbol, "SteamAPI_GetSteamInstallPath") && ctx->mem.base) {
            static const char kSteamPath[] = "C:\\Program Files (x86)\\Steam";
            uint32_t va = x86_guest_alloc(ctx, sizeof(kSteamPath), 1);
            if (va) memcpy(ctx->mem.base + va, kSteamPath, sizeof(kSteamPath));
            *out = va;
            return 1;
        }
    }
    return 0;
}

extern "C" void* trt_pe32_trap_host_fn(int index);
extern "C" char trt_pe32_missing_import_marker;
extern "C" int trt_pe32_trap_is_delay(int index);
extern "C" void* trt_pe32_delay_resolve(int index);
extern "C" int trt_pe32_guest_va_for_host(void* host_fn, uint32_t* out_va);
extern "C" int trt_pe32_trap_is_delay(int index);
extern "C" void* trt_pe32_delay_resolve(int index);
extern "C" int trt_pe32_guest_va_for_host(void* host_fn, uint32_t* out_va);
extern "C" int trt_pe32_trap_is_delay(int index);
extern "C" void* trt_pe32_delay_resolve(int index);
extern "C" int trt_pe32_guest_va_for_host(void* host_fn, uint32_t* out_va);

// Test/introspection hook: is this import __cdecl (caller cleans)?
extern "C" int x86_is_cdecl(const char* module, const char* symbol) {
    return lookup_cdecl(module, symbol);
}
extern "C" int x86_arg_count(const char* module, const char* symbol) {
    return lookup_arg_count(module, symbol);
}

// Dispatch one imported call. trap_index is -1 when the caller already knows
// the module/symbol (direct call path).
extern "C" uint32_t x86_dispatch_import(x86_context* ctx, int trap_index,
                                        const char* module, const char* symbol,
                                        int* out_nargs, int* out_cdecl) {
    uint32_t args[16];
    uint32_t esp = ctx->regs.esp + 4; // skip return address
    for (int i = 0; i < 16; i++) args[i] = x86_mem_read32(ctx, esp + i * 4);

    int cdecl_call = lookup_cdecl(module, symbol);
    int nargs = lookup_arg_count(module, symbol);
    void* fn = (trap_index >= 0) ? trt_pe32_trap_host_fn(trap_index) : nullptr;
    const bool missing = fn == &trt_pe32_missing_import_marker;
    const bool intrinsic = fn == &trt_pe32_intrinsic_marker;
    if (missing || intrinsic) fn = nullptr;

    uint32_t result = 0;
    const bool handled = special_import(ctx, module, symbol, args, &result) != 0;
    const bool unknown_ordinal_abi = symbol && symbol[0] == '#' && nargs < 0 && !cdecl_call;
    if ((missing || intrinsic || unknown_ordinal_abi) && !handled) {
        // A guessed return or stdcall cleanup can leave a corrupt guest stack.
        char buf[256];
        snprintf(buf, sizeof(buf), "x86_bridge: %s for %s!%s; guest stopped",
                 missing ? "unresolved import" : intrinsic ? "unhandled CRT intrinsic" : "unknown ordinal ABI",
                 module, symbol && symbol[0] ? symbol : "#ordinal");
        if (ctx->log) ctx->log(buf);
        *out_nargs = 0;
        *out_cdecl = 0;
        ctx->running = 0;
        ctx->execution = X86_EXEC_UNHANDLED_TRAP;
        return 0;
    }
    if (nargs < 0) {
        nargs = trt_dynamic_deduce_arg_count(module, symbol);
        char buf[256];
        snprintf(buf, sizeof(buf),
                 "x86_bridge: [HONEST-FAIL] %s!%s deduced stdcall nargs=%d",
                 module, symbol ? symbol : "?", nargs);
        if (ctx->log) ctx->log(buf);
    }

    if (handled) {
        *out_nargs = nargs;
        *out_cdecl = cdecl_call;
        return result;
    }

    // Delay-load trap: armed unresolved at load, resolve on first
    // dispatch (patches the trap; failure stays retryable and falls
    // through to the named honest-fail return below). A resolved
    // sibling-DLL export is guest code: redirect EIP to its guest VA
    // with the return address still on the stack, exactly as a static
    // guest-VA IAT binding would have entered it.
    if (!fn && trap_index >= 0 && trt_pe32_trap_is_delay(trap_index)) {
        fn = trt_pe32_delay_resolve(trap_index);
        uint32_t guest_va = 0;
        if (fn && trt_pe32_guest_va_for_host(fn, &guest_va)) {
            ctx->regs.eip = guest_va;
            *out_nargs = 0;
            *out_cdecl = 0;
            return 0;
        }
    }

    if (!fn && symbol && symbol[0]) fn = trt_resolve_symbol(module, symbol);
    if (fn && ((symbol && symbol[0] == '?') ||
               mod_eq(module, "msvcr100") ||
               strncasecmp(module, "msvcp", 5) == 0 ||
               strncasecmp(module, "vcruntime", 9) == 0)) {
        // Never invoke 64-bit host CRT/C++ thunks for PE32 callers.
        fn = nullptr;
    }
    if (!fn) {
        uint32_t syn_val = (uint32_t)trt_dynamic_deduce_return_val(module, symbol);
        char buf[256];
        snprintf(buf, sizeof(buf), "x86_bridge: [HONEST-FAIL] unresolved %s!%s -> honest-fail return 0x%x",
                 module, symbol ? symbol : "?", syn_val);
        if (ctx->log) ctx->log(buf);
        *out_nargs = nargs;
        *out_cdecl = cdecl_call;
        return syn_val;
    }
    result = x86_call_fn(ctx, fn, module, symbol, args, nargs);
    *out_nargs = nargs;
    *out_cdecl = cdecl_call;
    return result;
}

// Legacy entry point kept for direct callers.
extern "C" uint32_t x86_import_thunk_handler(x86_context* ctx, const char* module,
                                             const char* symbol) {
    uint32_t args[16];
    uint32_t esp = ctx->regs.esp + 4;
    for (int i = 0; i < 16; i++) args[i] = x86_mem_read32(ctx, esp + i * 4);
    int nargs = lookup_arg_count(module, symbol);
    if (nargs < 0) nargs = 4;
    return x86_call_bridge(ctx, module, symbol, args, nargs);
}
