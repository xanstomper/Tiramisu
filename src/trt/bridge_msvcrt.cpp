// tiramisu/src/trt/bridge_msvcrt.cpp
// MSVCRT (msvcrt.dll) C-runtime bridge for MinGW / GCC / legacy Win64 PEs
// (such as Godot / SDL / custom C++ games importing msvcrt.dll).
//
// Translates Win64 C-runtime semantics cleanly:
//   - __iob_func() 48-byte Win64 FILE array + VFS-routed FILE*/fd table
//   - Windows paths (Z:\, C:\) through trt_vfs_resolve_utf16_rw
//   - Win64 CRT globals (__initenv, _commode, _fmode, _timezone, _tzname)
//   - _setjmp / longjmp Win64 register+XMM ABI (x86_64)
//   - __builtin_ms_va_list formatting (_vsnprintf, _vsnprintf_s, _vscprintf,
//     fprintf, vfprintf, fwprintf) with %ls / %s Windows width rules
//   - Guest-ABI callbacks for _initterm, qsort, bsearch, atexit, _beginthreadex
#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <direct.h>
#  include <io.h>
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <sys/utime.h>
#  include <sys/locking.h>
#  include <setjmp.h>
#else
#  include <fcntl.h>
#  include <pthread.h>
#  include <sys/stat.h>
#  include <unistd.h>
#  include <utime.h>
#endif

#include "bridge_msvcrt.h"
#include "thunk.h"
#include "images.h"
#include "trt.h"

// Settings knob (memory_budget_mb); weak symbol keeps offline tests green
// when src/host/settings.cpp is not in the test binary. Missing definition
// resolves to 0 -> crt_malloc keeps the 256 MB default.
extern "C" int trt_settings_memory_budget_mb(void) __attribute__((weak));

// 5 GB memory-budget governor (bridge_membudget.cpp): the CRT malloc family
// used to be a raw pass-through to host malloc — real committed memory the
// ledger never saw. Every guest CRT allocation charges commit + VA now.
extern "C" int trt_mem_budget_charge_commit(u64 bytes);
extern "C" void trt_mem_budget_discharge_commit(u64 bytes);
extern "C" int trt_mem_budget_charge_va(u64 bytes);
extern "C" void trt_mem_budget_discharge_va(u64 bytes);
extern "C" void* TRT_STDCALL trt_EncodePointer(void* p);
extern "C" u64 TRT_STDCALL trt_CreateThread(void* attrs, void* stack_size, void* routine,
                                            void* param, u32 flags, u32* tid);
extern "C" int TRT_STDCALL trt_CloseHandle(void* handle);
extern "C" int TRT_STDCALL trt_QueryPerformanceCounter(i64* out);
extern "C" int TRT_STDCALL trt_QueryPerformanceFrequency(i64* out);
// Win32 stdio pseudo-handles: the CRT standard streams share the same
// synthetic console path as GetStdHandle/ReadFile/WriteFile.
extern "C" int TRT_STDCALL trt_WriteFile(void* h, const void* buf, u32 bytes,
                                         u32* written, void* overlapped);
extern "C" int TRT_STDCALL trt_ReadFile(void* h, void* buf, u32 bytes,
                                        u32* read, void* overlapped);

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thread>
#include <time.h>
#if defined(__x86_64__) || defined(_M_X64)
#  include <emmintrin.h>
#endif
#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <memory>
#include <vector>
#include <mutex>
#include <new>
#include <unordered_map>

// Defined with the sweep-3 CRT helpers below; msvcrt.dll exports
// printf/wprintf too and they were missing from k_msvcrt_fns, so a
// PE32 caller got a synthesized return and no output at all.
static i32 TRT_GUEST_ABI crt_s3_printf(const char* fmt, ...);
static i32 TRT_GUEST_ABI crt_s3_wprintf(const u16* wfmt, ...);

namespace {

// ---------- kernel32 resolution helpers -----------------------------------
void* k32_sym(const char* name) {
  return trt_resolve_module(nullptr, "kernel32.dll", name, 0);
}

typedef void  (TRT_GUEST_ABI* pfn_ExitProcess)(u32);
typedef void  (TRT_GUEST_ABI* pfn_ExitThread)(u32);
typedef void* (TRT_GUEST_ABI* pfn_CreateThread)(void*, u64, void*, void*, u32, u32*);
typedef u32   (TRT_GUEST_ABI* pfn_GetCurrentProcessId)(void);
typedef u32   (TRT_GUEST_ABI* pfn_GetEnvA)(const char*, char*, u32);
typedef i32   (TRT_GUEST_ABI* pfn_SetEnvA)(const char*, const char*);
typedef u32   (TRT_GUEST_ABI* pfn_GetCurrentDirW)(u32, u16*);
typedef i32   (TRT_GUEST_ABI* pfn_SetCurrentDirW)(const u16*);

// ---------- TLS errno & CRT global data -----------------------------------
#if defined(_WIN32)
__declspec(thread) i32 t_msvcrt_errno = 0;
#else
__thread i32 t_msvcrt_errno = 0;
#endif

char  g_prog_name[] = "Z:\\game.exe";
char* g_argv_arr[2] = {g_prog_name, nullptr};
char* g_empty_env[1] = {nullptr};
char** g_msvcrt_initenv = g_empty_env;
char** g_msvcrt_environ = g_empty_env;
char*  g_msvcrt_acmdln = g_prog_name;
static u16 g_wcmdln_empty[1] = {0};
static u16* g_msvcrt_wcmdln = g_wcmdln_empty;  // run390: _wcmdln data
char** g_msvcrt_argv = g_argv_arr;
i32   g_msvcrt_argc = 1;
i32   g_msvcrt_commode = 0;
i32   g_msvcrt_fmode = 0x8000;  // _O_BINARY
i32   g_msvcrt_timezone = 0;
i32   g_msvcrt_daylight = 0;
char  g_tz_utc[] = "UTC";
char* g_msvcrt_tzname[2] = {g_tz_utc, g_tz_utc};
i32   g_msvcrt_sys_nerr = 43;  // Wine errno.c MSVCRT__sys_errlist size - 1 (42c95e676ec8)
i32   g_msvcrt_adjust_fdiv = 0;  // Wine math.c MSVCRT__adjust_fdiv (42c95e676ec8)
i32   g_app_type = 2;  // GUI
i32   g_err_mode = 0;
void* g_user_matherr = nullptr;
void* g_sig_handlers[32];

// ---------- CRT locks (_lock / _unlock) -----------------------------------
constexpr int k_num_crt_locks = 64;
#ifdef _WIN32
CRITICAL_SECTION g_crt_locks[k_num_crt_locks];
volatile LONG g_locks_ready = 0;
CRITICAL_SECTION g_file_lock;
void ensure_locks(void) {
  if (InterlockedCompareExchange(&g_locks_ready, 1, 0) == 0) {
    for (int i = 0; i < k_num_crt_locks; ++i)
      InitializeCriticalSection(&g_crt_locks[i]);
    InitializeCriticalSection(&g_file_lock);
    InterlockedExchange(&g_locks_ready, 2);
  }
  while (g_locks_ready != 2) {}
}
void file_lock(void)   { ensure_locks(); EnterCriticalSection(&g_file_lock); }
void file_unlock(void) { LeaveCriticalSection(&g_file_lock); }
void TRT_GUEST_ABI crt_lock(i32 n)   { ensure_locks(); EnterCriticalSection(&g_crt_locks[n & 63]); }
void TRT_GUEST_ABI crt_unlock(i32 n) { ensure_locks(); LeaveCriticalSection(&g_crt_locks[n & 63]); }
#else
pthread_mutex_t g_crt_locks[k_num_crt_locks];
pthread_once_t  g_locks_once = PTHREAD_ONCE_INIT;
pthread_mutex_t g_file_lock = PTHREAD_MUTEX_INITIALIZER;
void init_crt_locks(void) {
  pthread_mutexattr_t attr;
  pthread_mutexattr_init(&attr);
  pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
  for (int i = 0; i < k_num_crt_locks; ++i)
    pthread_mutex_init(&g_crt_locks[i], &attr);
  pthread_mutexattr_destroy(&attr);
}
void file_lock(void)   { pthread_mutex_lock(&g_file_lock); }
void file_unlock(void) { pthread_mutex_unlock(&g_file_lock); }
void TRT_GUEST_ABI crt_lock(i32 n) {
  pthread_once(&g_locks_once, init_crt_locks);
  pthread_mutex_lock(&g_crt_locks[n & 63]);
}
void TRT_GUEST_ABI crt_unlock(i32 n) {
  pthread_once(&g_locks_once, init_crt_locks);
  pthread_mutex_unlock(&g_crt_locks[n & 63]);
}
#endif

// ---------- UTF helpers & path resolution ---------------------------------
void ascii_to_u16(const char* s, u16* w, size_t cap) {
  if (!w || cap == 0) return;
  size_t i = 0;
  if (s) {
    for (; s[i] && i + 1 < cap; ++i) w[i] = (u16)(u8)s[i];
  }
  w[i] = 0;
}

void u16_to_ascii(const u16* w, char* out, size_t cap) {
  if (!out || cap == 0) return;
  size_t i = 0;
  if (w) {
    for (; w[i] && i + 1 < cap; ++i) out[i] = (w[i] < 0x80) ? (char)w[i] : '?';
  }
  out[i] = 0;
}

bool mode_writes(const char* m) {
  if (!m) return false;
  for (; *m; ++m)
    if (*m == 'w' || *m == 'a' || *m == '+') return true;
  return false;
}

bool resolve_guest_path(const char* path8, const u16* path16, bool for_write,
                        char* host_out, size_t cap) {
  u16 wbuf[512];
  if (path16) {
    int rc = trt_vfs_resolve_utf16_rw(path16, for_write ? 1 : 0, host_out, cap);
    if (rc == 0) return true;
    u16_to_ascii(path16, host_out, cap);
    return false;
  }
  if (!path8) return false;
  ascii_to_u16(path8, wbuf, 512);
  if (trt_vfs_resolve_utf16_rw(wbuf, for_write ? 1 : 0, host_out, cap) == 0)
    return true;
  snprintf(host_out, cap, "%s", path8);
  return false;
}

// ---------- msvcrt 48-byte FILE* table & fd map ---------------------------
struct msvcrt_FILE {
  char* _ptr;
  i32   _cnt;
  i32   _pad0;
  char* _base;
  i32   _flag;
  i32   _file;
  i32   _charbuf;
  i32   _bufsiz;
  char* _tmpfname;
};
static_assert(sizeof(msvcrt_FILE) == 48, "Win64 msvcrt FILE must be 48 bytes");

constexpr int k_max_files = 256;
msvcrt_FILE g_files[k_max_files];
FILE*       g_os_files[k_max_files];
int         g_os_fds[k_max_files];
i32         g_os_textmode[k_max_files];
bool        g_files_inited = false;
int         g_maxstdio = 512;

void init_files_locked(void) {
  if (g_files_inited) return;
  g_files_inited = true;
  memset(g_files, 0, sizeof(g_files));
  memset(g_os_files, 0, sizeof(g_os_files));
  for (int i = 0; i < k_max_files; ++i) {
    g_os_fds[i] = -1;
    g_os_textmode[i] = 0x8000;  // _O_BINARY
  }
  g_files[0]._file = 0; g_os_files[0] = stdin;  g_os_fds[0] = 0; g_os_textmode[0] = 0x4000;
  g_files[1]._file = 1; g_os_files[1] = stdout; g_os_fds[1] = 1; g_os_textmode[1] = 0x4000;
  g_files[2]._file = 2; g_os_files[2] = stderr; g_os_fds[2] = 2; g_os_textmode[2] = 0x4000;
}

int std_pseudo_handle(int slot) {
  return slot == 0 ? -10 : slot == 1 ? -11 : -12;
}

// Guest stdio writes go through kernel32 WriteFile's synthetic console path
// (log ring for stdout/stderr, the same surface as GetStdHandle handles).
u64 std_stream_write(int slot, const void* buf, u64 bytes) {
  if (!buf || bytes == 0) return 0;
  const u64 chunk = bytes > 0xFFFFFFFFULL ? 0xFFFFFFFFULL : bytes;
  u32 written = 0;
  void* h = (void*)(intptr_t)std_pseudo_handle(slot);
  if (!trt_WriteFile(h, buf, (u32)chunk, &written, nullptr)) return 0;
  return (u64)written;
}

thread_local int t_stdin_pushback = -1;
thread_local bool t_stdin_eof = false;

u64 std_stream_read_stdin(void* buf, u64 bytes) {
  if (!buf || bytes == 0) return 0;
  u8* p = (u8*)buf;
  u64 got = 0;
  if (t_stdin_pushback >= 0) {
    p[got++] = (u8)t_stdin_pushback;
    t_stdin_pushback = -1;
  }
  if (got < bytes) {
    const u64 chunk = (bytes - got) > 0xFFFFFFFFULL ? 0xFFFFFFFFULL : (bytes - got);
    u32 n = 0;
    if (!trt_ReadFile((void*)(intptr_t)std_pseudo_handle(0), p + got,
                      (u32)chunk, &n, nullptr)) {
      n = 0;
    }
    got += n;
  }
  t_stdin_eof = (got == 0);
  return got;
}

int synth_stdin_getc(void) {
  unsigned char ch = 0;
  if (std_stream_read_stdin(&ch, 1) != 1) return EOF;
  return (int)ch;
}

int file_slot_of(const void* gf) {
  if (!gf) return -1;
  const uintptr_t p = (uintptr_t)gf;
  const uintptr_t b = (uintptr_t)&g_files[0];
  const uintptr_t e = (uintptr_t)&g_files[k_max_files];
  if (p < b || p >= e) return -1;
  if (((p - b) % sizeof(msvcrt_FILE)) != 0) return -1;
  int idx = (int)((p - b) / sizeof(msvcrt_FILE));
  if (idx < 0 || idx >= k_max_files || !g_os_files[idx]) return -1;
  return idx;
}

int free_file_slot_locked() {
  for (int i = 3; i < k_max_files; ++i) {
    if (g_os_fds[i] < 0) return i;
  }
  return -1;
}

void set_file_slot_locked(int slot, FILE* stream, int fd, i32 textmode = 0x8000) {
  g_files[slot] = {};
  g_files[slot]._file = slot;
  g_os_files[slot] = stream;
  g_os_fds[slot] = fd;
  g_os_textmode[slot] = textmode;
}

int alloc_file_slot(FILE* stream, int fd, i32 textmode = 0x8000) {
  if (fd < 0) return -1;
  file_lock();
  init_files_locked();
  const int slot = free_file_slot_locked();
  if (slot >= 0) set_file_slot_locked(slot, stream, fd, textmode);
  file_unlock();
  return slot;
}

FILE* os_file_of(void* gf, int* slot_out = nullptr) {
  file_lock();
  init_files_locked();
  int idx = file_slot_of(gf);
  FILE* osf = (idx >= 0) ? g_os_files[idx] : nullptr;
  if (slot_out) *slot_out = idx;
  file_unlock();
  return osf;
}

int host_fd_of(i32 gfd) {
  if (gfd >= 0 && gfd <= 2) return gfd;
  file_lock();
  init_files_locked();
  if (gfd >= 3 && gfd < k_max_files && g_os_fds[gfd] >= 0) {
    int fd = g_os_fds[gfd];
    file_unlock();
    return fd;
  }
  file_unlock();
  return (gfd >= 0) ? gfd : -1;
}

int set_errno_from_host(int e) {
  t_msvcrt_errno = e;
  return e;
}

// ---------- Win64 stat32 / stat64 layouts ----------------------------------
struct win64_stat32 {
  u32 st_dev;
  u16 st_ino;
  u16 st_mode;
  i16 st_nlink;
  i16 st_uid;
  i16 st_gid;
  u16 _pad;
  u32 st_rdev;
  i32 st_size;
  i32 w_atime;
  i32 w_mtime;
  i32 w_ctime;
};

struct win64_stat64 {
  u32 st_dev;
  u16 st_ino;
  u16 st_mode;
  i16 st_nlink;
  i16 st_uid;
  i16 st_gid;
  u16 _pad1;
  u32 st_rdev;
  u32 _pad2;
  i64 st_size;
  i64 w_atime;
  i64 w_mtime;
  i64 w_ctime;
};

// ---------- CRT Startup, locale & process ---------------------------------
u32 TRT_GUEST_ABI crt___lc_codepage_func(void) { return 0; }  // _CLOCALECP
i32 TRT_GUEST_ABI crt___mb_cur_max_func(void) { return 1; }
void* TRT_GUEST_ABI crt___iob_func(void) {
  file_lock();
  init_files_locked();
  file_unlock();
  return &g_files[0];
}
void TRT_GUEST_ABI crt___set_app_type(i32 t) { g_app_type = t; }
void TRT_GUEST_ABI crt___setusermatherr(void* f) { g_user_matherr = f; }
i32* TRT_GUEST_ABI crt__errno(void) { return &t_msvcrt_errno; }
i32 TRT_GUEST_ABI crt__getmaxstdio(void) { return g_maxstdio; }
i32 TRT_GUEST_ABI crt__setmaxstdio(i32 n) {
  g_maxstdio = n > 0 ? n : g_maxstdio;
  return g_maxstdio;
}
i32 TRT_GUEST_ABI crt__set_error_mode(i32 m) {
  i32 prev = g_err_mode;
  g_err_mode = m;
  return prev;
}
i32 TRT_GUEST_ABI crt__getpid(void) {
  if (auto fn = (pfn_GetCurrentProcessId)k32_sym("GetCurrentProcessId"))
    return (i32)fn();
  return 1;
}

typedef void (TRT_GUEST_ABI* pfn_initterm_cb)(void);
typedef i32  (TRT_GUEST_ABI* pfn_initterm_e_cb)(void);

void TRT_GUEST_ABI crt__initterm(void** start, void** end) {
  if (!start || !end) return;
  for (void** p = start; p < end; ++p) {
    if (*p) ((pfn_initterm_cb)(*p))();
  }
}

i32 TRT_GUEST_ABI crt__initterm_e(void** start, void** end) {
  if (!start || !end) return 0;
  for (void** p = start; p < end; ++p) {
    if (*p) {
      i32 r = ((pfn_initterm_e_cb)(*p))();
      if (r != 0) return r;
    }
  }
  return 0;
}

i32 TRT_GUEST_ABI crt___getmainargs(i32* argc, char*** argv, char*** env,
                                    i32 do_wildcard, void* start_info) {
  (void)do_wildcard; (void)start_info;
  if (argc) *argc = 1;
  if (argv) *argv = g_argv_arr;
  if (env) *env = g_empty_env;
  return 0;
}

constexpr int k_max_atexit = 256;
pfn_initterm_cb g_atexit[k_max_atexit];
int g_atexit_n = 0;

void run_atexit(void) {
  file_lock();
  int n = g_atexit_n;
  g_atexit_n = 0;
  file_unlock();
  for (int i = n - 1; i >= 0; --i) {
    if (g_atexit[i]) g_atexit[i]();
  }
}

i32 TRT_GUEST_ABI crt_atexit(void* fn) {
  if (!fn) return -1;
  file_lock();
  if (g_atexit_n >= k_max_atexit) { file_unlock(); return -1; }
  g_atexit[g_atexit_n++] = (pfn_initterm_cb)fn;
  file_unlock();
  return 0;
}

// _onexit registers a function to run at exit and returns the function on
// success (NULL when the table is full). The real CRT implements atexit()
// in terms of _onexit(), so both share the one g_atexit table and run LIFO
// from run_atexit()/crt__cexit().
void* TRT_GUEST_ABI crt__onexit(void* fn) {
  if (!fn) return nullptr;
  file_lock();
  if (g_atexit_n >= k_max_atexit) { file_unlock(); return nullptr; }
  g_atexit[g_atexit_n++] = (pfn_initterm_cb)fn;
  file_unlock();
  return fn;
}

void TRT_GUEST_ABI crt__cexit(void) { run_atexit(); }
// _c_exit: flush stdio buffers and clean up WITHOUT running atexit
// handlers, then return to the caller (BatteryInfoView/SplinterCell
// family). Unlike _cexit it must not run atexit; unlike _exit it
// does not terminate the process.
void TRT_GUEST_ABI crt__c_exit(void) {
  fflush(nullptr);
  trt_core_log("msvcrt: _c_exit (flush, no atexit, return)");
}

// e127log: the CRT exit family used to hop through k32_sym("ExitProcess"),
// so exit_caller named this bridge instead of the guest and the exit API
// was lost. Capture the guest return address at entry and route through
// trt_ExitProcess_with_caller_via with the API the guest called. Internal
// bridge callers of crt_abort/crt__exit pass their own (bridge) caller,
// which is truthful: the bridge initiated that exit.
// Macro, not a helper: __builtin_return_address(0) must expand in the
// guest-facing frame itself (nonzero frame levels are -Wframe-address).
#define CRT_GUEST_CALLER()   static_cast<u64>(reinterpret_cast<uintptr_t>(__builtin_return_address(0)))
static void crt_exit_via(i32 code, u64 caller, const char* via) {
  trt_ExitProcess_with_caller_via((u32)code, caller, via);
  _exit(code);  // unreachable when the exit path is honest
}

void TRT_GUEST_ABI crt_exit(i32 code) {
  const u64 caller = CRT_GUEST_CALLER();
  run_atexit();
  crt_exit_via(code, caller, "crt_exit");
}

// .212 DIAG: _exit/_Exit/quick_exit were NOT in the msvcrt bridge table, so
// a guest calling them fell through to the real CRT and died with zero
// logging. Log + exit via the logged ExitProcess path (no atexit: _exit
// semantics). If the .211 silent death is one of these, the log line names it.
void TRT_GUEST_ABI crt__exit(i32 code) {
  const u64 caller = CRT_GUEST_CALLER();
  char line[64];
  snprintf(line, sizeof(line), "msvcrt: _exit(%d) called (no atexit)", code);
  trt_core_log(line);
  crt_exit_via(code, caller, "_exit");
}
void TRT_GUEST_ABI crt__Exit(i32 code) {
  const u64 caller = CRT_GUEST_CALLER();
  char line[64];
  snprintf(line, sizeof(line), "msvcrt: _Exit(%d) called (no atexit)", code);
  trt_core_log(line);
  crt_exit_via(code, caller, "_Exit");
}
void TRT_GUEST_ABI crt_quick_exit(i32 code) {
  const u64 caller = CRT_GUEST_CALLER();
  // quick_exit runs at_quick_exit handlers, then _exit. The bridge has no
  // at_quick_exit registry, so this is _exit with a distinct log line.
  char line[64];
  snprintf(line, sizeof(line), "msvcrt: quick_exit(%d) called", code);
  trt_core_log(line);
  crt_exit_via(code, caller, "quick_exit");
}

void TRT_GUEST_ABI crt_abort(void) {
  const u64 caller = CRT_GUEST_CALLER();
  trt_core_log("msvcrt: abort() called -> ExitProcess(3)");
  crt_exit_via(3, caller, "abort");
}

void TRT_GUEST_ABI crt__amsg_exit(i32 rterr) {
  const u64 caller = CRT_GUEST_CALLER();
  char line[96];
  snprintf(line, sizeof(line), "msvcrt: _amsg_exit(%d)", rterr);
  trt_core_log(line);
  run_atexit();
  crt_exit_via(255, caller, "_amsg_exit");
}

void TRT_GUEST_ABI crt__assert(const char* expr, const char* file, u32 line) {
  const u64 caller = CRT_GUEST_CALLER();
  char buf[256];
  snprintf(buf, sizeof(buf), "msvcrt: assertion failed: %s (%s:%u)",
           expr ? expr : "?", file ? file : "?", line);
  trt_core_log(buf);
  trt_core_log("msvcrt: abort() called -> ExitProcess(3)");
  crt_exit_via(3, caller, "abort");
}

u64 TRT_GUEST_ABI crt__beginthreadex(void* security, u32 stack_size,
                                     void* start_addr, void* arglist,
                                     u32 initflag, u32* thrdaddr) {
  auto fn = (pfn_CreateThread)k32_sym("CreateThread");
  if (!fn) { set_errno_from_host(EAGAIN); return 0; }
  return (u64)(uintptr_t)fn(security, (u64)stack_size, start_addr, arglist,
                            initflag, thrdaddr);
}

void TRT_GUEST_ABI crt__endthreadex(u32 retval) {
  if (auto fn = (pfn_ExitThread)k32_sym("ExitThread")) fn(retval);
}

// ---------- _setjmp / longjmp (Win64 ABI) ---------------------------------
#if !defined(_WIN32) && defined(__x86_64__)
__attribute__((naked)) i32 TRT_GUEST_ABI crt__setjmp(void*, void*) {
  __asm__ volatile(
      "movq %rdx, 0x00(%rcx)\n"
      "movq %rbx, 0x08(%rcx)\n"
      "leaq 8(%rsp), %rax\n"
      "movq %rax, 0x10(%rcx)\n"
      "movq %rbp, 0x18(%rcx)\n"
      "movq %rsi, 0x20(%rcx)\n"
      "movq %rdi, 0x28(%rcx)\n"
      "movq %r12, 0x30(%rcx)\n"
      "movq %r13, 0x38(%rcx)\n"
      "movq %r14, 0x40(%rcx)\n"
      "movq %r15, 0x48(%rcx)\n"
      "movq (%rsp), %rax\n"
      "movq %rax, 0x50(%rcx)\n"
      "movdqu %xmm6,  0x60(%rcx)\n"
      "movdqu %xmm7,  0x70(%rcx)\n"
      "movdqu %xmm8,  0x80(%rcx)\n"
      "movdqu %xmm9,  0x90(%rcx)\n"
      "movdqu %xmm10, 0xa0(%rcx)\n"
      "movdqu %xmm11, 0xb0(%rcx)\n"
      "movdqu %xmm12, 0xc0(%rcx)\n"
      "movdqu %xmm13, 0xd0(%rcx)\n"
      "movdqu %xmm14, 0xe0(%rcx)\n"
      "movdqu %xmm15, 0xf0(%rcx)\n"
      "xorl %eax, %eax\n"
      "ret\n");
}

__attribute__((naked)) void TRT_GUEST_ABI crt_longjmp(void*, i32) {
  __asm__ volatile(
      "movl %edx, %eax\n"
      "testl %eax, %eax\n"
      "jnz 1f\n"
      "movl $1, %eax\n"
      "1:\n"
      "movq 0x08(%rcx), %rbx\n"
      "movq 0x18(%rcx), %rbp\n"
      "movq 0x20(%rcx), %rsi\n"
      "movq 0x28(%rcx), %rdi\n"
      "movq 0x30(%rcx), %r12\n"
      "movq 0x38(%rcx), %r13\n"
      "movq 0x40(%rcx), %r14\n"
      "movq 0x48(%rcx), %r15\n"
      "movdqu 0x60(%rcx), %xmm6\n"
      "movdqu 0x70(%rcx), %xmm7\n"
      "movdqu 0x80(%rcx), %xmm8\n"
      "movdqu 0x90(%rcx), %xmm9\n"
      "movdqu 0xa0(%rcx), %xmm10\n"
      "movdqu 0xb0(%rcx), %xmm11\n"
      "movdqu 0xc0(%rcx), %xmm12\n"
      "movdqu 0xd0(%rcx), %xmm13\n"
      "movdqu 0xe0(%rcx), %xmm14\n"
      "movdqu 0xf0(%rcx), %xmm15\n"
      "movq 0x10(%rcx), %rsp\n"
      "jmpq *0x50(%rcx)\n");
}
#else
i32 TRT_GUEST_ABI crt__setjmp(void* env, void* frame) {
  (void)frame;
  return _setjmp((_JBTYPE*)env);
}
void TRT_GUEST_ABI crt_longjmp(void* env, i32 val) {
  ::longjmp((_JBTYPE*)env, val);
}
#endif

// ---------- memory allocation ---------------------------------------------
// Fail-visible huge-allocation probe: a straight pass-through malloc only
// returns NULL on absurd sizes, and the mixer retry-storm at
// CowData::_copy_on_write (measured: tid=11 hot loop, error path strings
// "core/os/memory.cpp"/"alloc_static") is exactly a NULL from here. Log the
// size when it exceeds any plausible game allocation so the guest-side
// garbage-size source becomes measurable.
//
// Budget: CRT allocations are real committed host memory, so they charge
// the ledger (commit + VA) like HeapAlloc does. Sizes are tracked in a
// registry (free needs the size to discharge); a pointer the registry
// never saw is freed uncharged, exactly like HeapFree treats foreign
// pointers.
namespace {
std::mutex g_crt_alloc_mu;
std::unordered_map<void*, size_t> g_crt_alloc;

bool crt_charge(size_t n) {
  if (!n) return true;
  if (trt_mem_budget_charge_va((u64)n) != 0) return false;
  if (trt_mem_budget_charge_commit((u64)n) != 0) {
    trt_mem_budget_discharge_va((u64)n);
    return false;
  }
  return true;
}
void crt_discharge(size_t n) {
  if (!n) return;
  trt_mem_budget_discharge_commit((u64)n);
  trt_mem_budget_discharge_va((u64)n);
}
void crt_track(void* p, size_t n) {
  if (!p) return;
  std::lock_guard<std::mutex> lk(g_crt_alloc_mu);
  g_crt_alloc[p] = n;
}
bool crt_untrack(void* p, size_t* n_out) {
  if (!p) return false;
  std::lock_guard<std::mutex> lk(g_crt_alloc_mu);
  auto it = g_crt_alloc.find(p);
  if (it == g_crt_alloc.end()) return false;
  if (n_out) *n_out = it->second;
  g_crt_alloc.erase(it);
  return true;
}
size_t crt_tracked_size(void* p) {
  if (!p) return 0;
  std::lock_guard<std::mutex> lk(g_crt_alloc_mu);
  auto it = g_crt_alloc.find(p);
  return it == g_crt_alloc.end() ? 0 : it->second;
}
}  // namespace

// .251 FIX: forget the CRT allocation registry on budget reset. After
// a guest force-kill, trt_mem_budget_reset() zeroes the ledgers, but
// the dead guest's tracked blocks stay in this registry; when teardown
// frees them, crt_free discharges against the zeroed ledger and trips
// the over-discharge tripwire (the .250 9/16-byte warnings, 13 lines
// after the reset). Clearing the registry makes those frees land as
// foreign pointers (freed uncharged, memory still released), matching
// the reset's fresh-start fiction. Called only from
// trt_mem_budget_reset(), after the guest thread is joined, so no
// guest thread can be mid-alloc; a live host thread freeing a tracked
// block across the clear either discharges before it (normal) or finds
// no entry after it (freed uncharged) -- both safe.
extern "C" void trt_crt_forget_all(void) {
  std::lock_guard<std::mutex> lk(g_crt_alloc_mu);
  g_crt_alloc.clear();
}

void* TRT_GUEST_ABI crt_malloc(u64 sz) {
  // Settings knob: memory_budget_mb caps the single-allocation refusal
  // threshold. Default 256 MB; a user can raise it for big allocators
  // (Unreal-class) or lower it to catch runaway allocations early.
  // Weak symbol (declared at file scope below): offline test binaries
  // without settings.cpp keep the 256 MB default (weak resolves to 0).
  u64 cap = 268435456ull;  // 256 MB default
  const int mb = trt_settings_memory_budget_mb ? trt_settings_memory_budget_mb() : 0;
  if (mb > 0) cap = (u64)mb * 1048576ull;
  if (sz > cap) {
    static unsigned huge_named = 0;  // racy counter; only used for log caps
    const unsigned n = huge_named;
    if (n < 8) {
      char hl[96];
      snprintf(hl, sizeof(hl),
               "msvcrt: malloc(sz=%llu) -> NULL (huge; call #%u)",
               (unsigned long long)sz, n + 1);
      trt_core_log(hl);
      huge_named = n + 1;
    }
    return nullptr;
  }
  const size_t n = (size_t)sz;
  if (!crt_charge(n)) return nullptr;  // budget refusal (1455/8 set)
  void* p = malloc(n ? n : 1);
  if (!p) {
    crt_discharge(n);
    return nullptr;
  }
  crt_track(p, n);
  return p;
}
void* TRT_GUEST_ABI crt_calloc(u64 n, u64 sz) {
  const size_t total = (size_t)n * (size_t)sz;
  if (n && sz && total / (size_t)n != (size_t)sz) return nullptr;  // overflow
  if (!crt_charge(total)) return nullptr;
  void* p = calloc((size_t)n, (size_t)sz);
  if (!p) {
    crt_discharge(total);
    return nullptr;
  }
  crt_track(p, total);
  return p;
}
// defined below; realloc(p, 0) frees
void TRT_GUEST_ABI crt_free(void* p);
void* TRT_GUEST_ABI crt_realloc(void* p, u64 sz) {
  if (!p) return crt_malloc(sz);
  if (!sz) { crt_free(p); return nullptr; }
  const size_t old = crt_tracked_size(p);
  const size_t want = (size_t)sz;
  // charge only the delta (a realloc that grows by a few bytes near the
  // ceiling must not refuse spuriously); discharge the shrink after success
  const size_t delta = want > old ? want - old : 0;
  if (delta && !crt_charge(delta)) return nullptr;
  void* np = realloc(p, want);
  if (!np) {
    if (delta) crt_discharge(delta);
    return nullptr;
  }
  crt_untrack(p, nullptr);
  crt_track(np, want);
  if (old > want) crt_discharge(old - want);
  return np;
}
void  TRT_GUEST_ABI crt_free(void* p) {
  if (!p) return;
  size_t n = 0;
  if (crt_untrack(p, &n)) crt_discharge(n);
  free(p);
}

void* TRT_GUEST_ABI crt__aligned_malloc(u64 sz, u64 align) {
  if (align < sizeof(void*)) align = sizeof(void*);
  if ((align & (align - 1)) != 0) { set_errno_from_host(EINVAL); return nullptr; }
  const size_t n = (size_t)sz;
  if (!crt_charge(n)) return nullptr;
  void* p = nullptr;
#ifdef _WIN32
  p = _aligned_malloc(n ? n : 1, (size_t)align);
#else
  if (posix_memalign(&p, (size_t)align, n ? n : 1) != 0) p = nullptr;
#endif
  if (!p) {
    crt_discharge(n);
    return nullptr;
  }
  crt_track(p, n);
  return p;
}

void TRT_GUEST_ABI crt__aligned_free(void* p) {
  if (!p) return;
  size_t n = 0;
  if (crt_untrack(p, &n)) crt_discharge(n);
#ifdef _WIN32
  _aligned_free(p);
#else
  free(p);
#endif
}

// Run 422: _aligned_realloc had no implementation (os-fallback import).
// Real CRT semantics: the old block is left untouched when the request
// fails, contents up to min(old, new) are preserved, and the result is
// still aligned. The CRT keeps the block's original alignment; a caller
// that asks for a different alignment here gets the smaller of the two,
// which is never an over-promise.
void* TRT_GUEST_ABI crt__aligned_realloc(void* p, u64 sz, u64 align) {
  if (!p) return crt__aligned_malloc(sz, align);
  if (!sz) { crt__aligned_free(p); return nullptr; }
  const size_t old = crt_tracked_size(p);
  const size_t want = (size_t)sz;
  void* np = crt__aligned_malloc(sz, align);
  if (!np) return nullptr;  // original block still owned by the caller
  memcpy(np, p, old < want ? old : want);
  crt__aligned_free(p);
  return np;
}

// ---------- mem / string / ctype ------------------------------------------
void* TRT_GUEST_ABI crt_memcpy(void* d, const void* s, u64 n) {
  return (d && s && n) ? memcpy(d, s, (size_t)n) : d;
}
void* TRT_GUEST_ABI crt_memmove(void* d, const void* s, u64 n) {
  return (d && s && n) ? memmove(d, s, (size_t)n) : d;
}
void* TRT_GUEST_ABI crt_memset(void* d, i32 c, u64 n) {
  return (d && n) ? memset(d, c, (size_t)n) : d;
}
i32 TRT_GUEST_ABI crt_memcmp(const void* a, const void* b, u64 n) {
  return memcmp(a, b, (size_t)n);
}
void* TRT_GUEST_ABI crt_memchr(const void* s, i32 c, u64 n) {
  return (void*)memchr(s, c, (size_t)n);
}
i32 TRT_GUEST_ABI crt__memicmp(const void* a, const void* b, u64 n) {
  const u8* pa = (const u8*)a;
  const u8* pb = (const u8*)b;
  for (u64 i = 0; i < n; ++i) {
    int da = tolower(pa[i]), db = tolower(pb[i]);
    if (da != db) return da - db;
  }
  return 0;
}

u64   TRT_GUEST_ABI crt_strlen(const char* s) { return s ? (u64)strlen(s) : 0; }
i32   TRT_GUEST_ABI crt_strcmp(const char* a, const char* b) { return strcmp(a, b); }
i32   TRT_GUEST_ABI crt_strncmp(const char* a, const char* b, u64 n) { return strncmp(a, b, (size_t)n); }
i32   TRT_GUEST_ABI crt_strcoll(const char* a, const char* b) { return strcmp(a, b); }
u64   TRT_GUEST_ABI crt_strxfrm(char* d, const char* s, u64 n) {
  size_t l = strlen(s);
  if (d && n > 0) {
    size_t c = l < (size_t)n ? l : (size_t)n - 1;
    memcpy(d, s, c);
    d[c] = 0;
  }
  return (u64)l;
}
i32   TRT_GUEST_ABI crt__stricmp(const char* a, const char* b) {
  while (*a && *b) {
    int d = tolower((u8)*a) - tolower((u8)*b);
    if (d) return d;
    ++a; ++b;
  }
  return tolower((u8)*a) - tolower((u8)*b);
}
char* TRT_GUEST_ABI crt_strcpy(char* d, const char* s) { return strcpy(d, s); }
i32   TRT_GUEST_ABI crt_strcpy_s(char* d, u64 sz, const char* s) {
  const i32 result = trt_crt_copy_secure(d, sz, s, SIZE_MAX, false);
  return result ? set_errno_from_host(result) : 0;
}
static i32 TRT_GUEST_ABI crt_strncpy_s(char* d, u64 sz, const char* s, u64 count) {
  if (!count) {
    if (d && sz) d[0] = 0;
    return 0;
  }
  const i32 result = trt_crt_copy_secure(d, sz, s, count, count == SIZE_MAX);
  if (result == EINVAL || result == ERANGE) set_errno_from_host(result);
  return result;
}

char* TRT_GUEST_ABI crt_strncpy(char* d, const char* s, u64 n) { return strncpy(d, s, (size_t)n); }
char* TRT_GUEST_ABI crt_strcat(char* d, const char* s) { return strcat(d, s); }
i32   TRT_GUEST_ABI crt_strcat_s(char* d, u64 sz, const char* s) {
  if (!d || !sz || !s) { set_errno_from_host(EINVAL); return EINVAL; }
  size_t dl = strlen(d), sl = strlen(s);
  if (dl + sl >= sz) { d[0] = 0; set_errno_from_host(ERANGE); return ERANGE; }
  memcpy(d + dl, s, sl + 1);
  return 0;
}
char* TRT_GUEST_ABI crt_strncat(char* d, const char* s, u64 n) { return strncat(d, s, (size_t)n); }
char* TRT_GUEST_ABI crt_strchr(const char* s, i32 c) { return (char*)strchr(s, c); }
char* TRT_GUEST_ABI crt_strrchr(const char* s, i32 c) { return (char*)strrchr(s, c); }
char* TRT_GUEST_ABI crt_strstr(const char* h, const char* n) { return (char*)strstr(h, n); }
char* TRT_GUEST_ABI crt_strpbrk(const char* s, const char* a) { return (char*)strpbrk(s, a); }
u64   TRT_GUEST_ABI crt_strcspn(const char* s, const char* r) { return (u64)strcspn(s, r); }
u64   TRT_GUEST_ABI crt_strspn(const char* s, const char* a) { return (u64)strspn(s, a); }
char* TRT_GUEST_ABI crt__strdup(const char* s) {
  if (!s) return nullptr;
  const size_t n = strlen(s) + 1;
  char* p = (char*)crt_malloc((u64)n);  // charged + tracked (freed via free)
  if (p) memcpy(p, s, n);
  return p;
}
char* TRT_GUEST_ABI crt_strerror(i32 e) { return strerror(e); }
i32 TRT_GUEST_ABI crt_strerror_s(char* buf, u64 sz, i32 errnum) {
  if (!buf || !sz) {
    set_errno_from_host(EINVAL);
    return EINVAL;
  }
  const char* msg = strerror(errnum);
  if (!msg) msg = "Unknown error";
  size_t len = strlen(msg);
  if (len < sz) {
    memcpy(buf, msg, len + 1);
  } else {
    if (sz > 1) memcpy(buf, msg, sz - 1);
    buf[sz - 1] = 0;
  }
  return 0;
}

i64   TRT_GUEST_ABI crt_strtol(const char* s, char** end, i32 base) { return (i64)strtol(s, end, base); }
u32 TRT_GUEST_ABI crt_strtoul(const char* s, char** end, i32 base) {
  // On Windows unsigned long is 32 bits, including for PE64 guests on LP64 hosts.
  if (!s || base < 0 || base == 1 || base > 36) {
    if (end) *end = const_cast<char*>(s);
    t_msvcrt_errno = EINVAL;
    return 0;
  }
  const char* digits = s;
  while (isspace((unsigned char)*digits)) ++digits;
  const bool negative = *digits == '-';
  if (*digits == '-' || *digits == '+') ++digits;
  if (isspace((unsigned char)*digits) || *digits == '-' || *digits == '+') {
    if (end) *end = const_cast<char*>(s);
    return 0;
  }
  char* stop = nullptr;
  const u64 value = strtoull(digits, &stop, base);
  if (end) *end = stop == digits ? const_cast<char*>(s) : stop;
  if (value > UINT32_MAX) {
    t_msvcrt_errno = ERANGE;
    return UINT32_MAX;
  }
  return negative ? 0u - (u32)value : (u32)value;
}
i64   TRT_GUEST_ABI crt__strtoi64(const char* s, char** end, i32 base) { return (i64)strtoll(s, end, base); }
u64   TRT_GUEST_ABI crt__strtoui64(const char* s, char** end, i32 base) { return (u64)strtoull(s, end, base); }
i32   TRT_GUEST_ABI crt_atoi(const char* s) { return s ? atoi(s) : 0; }
double TRT_GUEST_ABI crt_atof(const char* s) { return s ? atof(s) : 0.0; }
i32   TRT_GUEST_ABI crt__itoa_s(i32 val, char* buf, u64 sz, i32 radix) {
  if (!buf || sz == 0 || radix < 2 || radix > 36) return EINVAL;
  static const char dig[] = "0123456789abcdefghijklmnopqrstuvwxyz";
  char tmp[40];
  int pos = 0;
  bool neg = (val < 0 && radix == 10);
  u32 uv = neg ? (u32)(-(i64)val) : (u32)val;
  do { tmp[pos++] = dig[uv % (u32)radix]; uv /= (u32)radix; } while (uv);
  if (neg) tmp[pos++] = '-';
  if ((u64)pos + 1 > sz) { buf[0] = 0; return ERANGE; }
  for (int i = 0; i < pos; ++i) buf[i] = tmp[pos - 1 - i];
  buf[pos] = 0;
  return 0;
}

char* TRT_GUEST_ABI crt__ultoa(u32 value, char* buf, i32 radix) {
  if (!buf || radix < 2 || radix > 36) {
    set_errno_from_host(EINVAL);
    return nullptr;
  }
  const char* digits = "0123456789abcdefghijklmnopqrstuvwxyz";
  char reversed[32];
  size_t length = 0;
  do {
    reversed[length++] = digits[value % static_cast<u32>(radix)];
    value /= static_cast<u32>(radix);
  } while (value);
  for (size_t i = 0; i < length; ++i) buf[i] = reversed[length - i - 1];
  buf[length] = '\0';
  return buf;
}

// Wide UTF-16LE string functions
u64 TRT_GUEST_ABI crt_wcslen(const u16* s) {
  if (!s) return 0;
  u64 n = 0;
  while (s[n]) ++n;
  return n;
}
i32 TRT_GUEST_ABI crt_wcscmp(const u16* a, const u16* b) {
  while (*a && *a == *b) { ++a; ++b; }
  return (i32)*a - (i32)*b;
}
i32 TRT_GUEST_ABI crt_wcscoll(const u16* a, const u16* b) { return crt_wcscmp(a, b); }
u64 TRT_GUEST_ABI crt_wcsxfrm(u16* d, const u16* s, u64 n) {
  u64 l = crt_wcslen(s);
  if (d && n > 0) {
    u64 c = l < n ? l : n - 1;
    memcpy(d, s, (size_t)c * 2);
    d[c] = 0;
  }
  return l;
}
u16* TRT_GUEST_ABI crt_wcscpy(u16* d, const u16* s) {
  u16* p = d;
  while ((*p++ = *s++) != 0) {}
  return d;
}
i32 TRT_GUEST_ABI crt_wcscpy_s(u16* d, u64 sz, const u16* s) {
  if (!d || !sz || !s) return EINVAL;
  u64 l = crt_wcslen(s);
  if (l >= sz) { d[0] = 0; return ERANGE; }
  memcpy(d, s, (size_t)(l + 1) * 2);
  return 0;
}
i32 TRT_GUEST_ABI crt_wcsncpy_s(u16* d, u64 sz, const u16* s, u64 count) {
  if (!d || !sz) {
    set_errno_from_host(EINVAL);
    return EINVAL;
  }
  if (!count) {
    d[0] = 0;
    return 0;
  }
  if (!s) {
    d[0] = 0;
    set_errno_from_host(EINVAL);
    return EINVAL;
  }
  const bool truncate = (count == (u64)-1 || count == 0xFFFFFFFFu);
  u64 slen = 0;
  while (s[slen] && (truncate ? slen < sz : slen < count)) ++slen;
  if (!truncate && slen >= sz) {
    d[0] = 0;
    set_errno_from_host(ERANGE);
    return ERANGE;
  }
  if (truncate && slen >= sz) {
    if (sz > 1) memcpy(d, s, (size_t)(sz - 1) * 2);
    d[sz - 1] = 0;
    return 80; // STRUNCATE
  }
  if (slen) memcpy(d, s, (size_t)slen * 2);
  d[slen] = 0;
  return 0;
}
i64 TRT_GUEST_ABI crt_wcstol(const u16* s, u16** end, i32 base) {
  char buf[128];
  u16_to_ascii(s, buf, sizeof(buf));
  char* e8 = nullptr;
  long v = strtol(buf, &e8, base);
  if (end) *end = (u16*)(s + (e8 ? (size_t)(e8 - buf) : 0));
  return (i64)v;
}
u64 TRT_GUEST_ABI crt_mbstowcs(u16* d, const char* s, u64 n) {
  if (!s) return 0;
  size_t l = strlen(s);
  if (!d) return (u64)l;
  u64 i = 0;
  for (; i < n && s[i]; ++i) d[i] = (u16)(u8)s[i];
  if (i < n) d[i] = 0;
  return i;
}
u64 TRT_GUEST_ABI crt_wcstombs(char* d, const u16* s, u64 n) {
  if (!s) return 0;
  u64 l = crt_wcslen(s);
  if (!d) return l;
  u64 i = 0;
  for (; i < n && s[i]; ++i) d[i] = s[i] < 0x80 ? (char)s[i] : '?';
  if (i < n) d[i] = 0;
  return i;
}

i32 TRT_GUEST_ABI crt_isalnum(i32 c)  { return isalnum((u8)c); }
i32 TRT_GUEST_ABI crt_isalpha(i32 c)  { return isalpha((u8)c); }
i32 TRT_GUEST_ABI crt_isdigit(i32 c)  { return isdigit((u8)c); }
i32 TRT_GUEST_ABI crt_isspace(i32 c)  { return isspace((u8)c); }
i32 TRT_GUEST_ABI crt_isxdigit(i32 c) { return isxdigit((u8)c); }
i32 TRT_GUEST_ABI crt_tolower(i32 c)  { return (c == -1) ? -1 : tolower((u8)c); }
i32 TRT_GUEST_ABI crt_toupper(i32 c)  { return (c == -1) ? -1 : toupper((u8)c); }
u16 TRT_GUEST_ABI crt_towlower(u16 c) { return (c < 128) ? (u16)tolower((u8)c) : c; }
u16 TRT_GUEST_ABI crt_towupper(u16 c) { return (c < 128) ? (u16)toupper((u8)c) : c; }
// Run 102: _pctype is the classic 257-entry classification table (index
// c+1, so EOF at [0]); _isctype tests a character against a mask of the
// same _UPPER/_LOWER/... bits the table carries.
static u16 g_pctype_table[257];
static bool g_pctype_ready = false;
static u16* pctype_table() {
  if (!g_pctype_ready) {
    g_pctype_ready = true;
    for (int c = -1; c < 256; ++c) {
      u16 mask = 0;
      if (c >= 0) {
        if (isupper(c)) mask |= 0x0001;
        if (islower(c)) mask |= 0x0002;
        if (isdigit(c)) mask |= 0x0004;
        if (isspace(c)) mask |= 0x0008;
        if (ispunct(c)) mask |= 0x0010;
        if (iscntrl(c)) mask |= 0x0020;
        if (c == ' ')   mask |= 0x0040;
        if (isxdigit(c)) mask |= 0x0080;
        if (isalpha(c)) mask |= 0x0100;
      }
      g_pctype_table[c + 1] = mask;
    }
  }
  return g_pctype_table;
}
u16* g_pctype_ptr = pctype_table();  // _pctype data export
i32 TRT_GUEST_ABI crt__isctype(i32 c, i32 mask) {
  if (c < -1 || c > 255) return 0;
  return (pctype_table()[c + 1] & (u16)mask) ? 1 : 0;
}
i32 TRT_GUEST_ABI crt__stricoll(const char* a, const char* b) {
  if (!a) a = "";
  if (!b) b = "";
  while (*a && *b) {
    const int d = tolower((u8)*a) - tolower((u8)*b);
    if (d) return d;
    ++a; ++b;
  }
  return tolower((u8)*a) - tolower((u8)*b);
}
i32 TRT_GUEST_ABI crt_iswctype(u16 c, u16 desc) {
  if (c >= 128) return 0;
  u16 mask = 0;
  if (isupper(c))  mask |= 0x0001;
  if (islower(c))  mask |= 0x0002;
  if (isdigit(c))  mask |= 0x0004;
  if (isspace(c))  mask |= 0x0008;
  if (ispunct(c))  mask |= 0x0010;
  if (iscntrl(c))  mask |= 0x0020;
  if (c == ' ')    mask |= 0x0040;
  if (isxdigit(c)) mask |= 0x0080;
  if (isalpha(c))  mask |= 0x0100;
  return (mask & desc) ? 1 : 0;
}

// ---------- locale --------------------------------------------------------
struct win_lconv {
  char* decimal_point; char* thousands_sep; char* grouping;
  char* int_curr_symbol; char* currency_symbol;
  char* mon_decimal_point; char* mon_thousands_sep; char* mon_grouping;
  char* positive_sign; char* negative_sign;
  char  int_frac_digits, frac_digits, p_cs_precedes, p_sep_by_space,
        n_cs_precedes, n_sep_by_space, p_sign_posn, n_sign_posn;
  u16*  _W_decimal_point; u16* _W_thousands_sep; u16* _W_int_curr_symbol;
  u16*  _W_currency_symbol; u16* _W_mon_decimal_point; u16* _W_mon_thousands_sep;
  u16*  _W_positive_sign; u16* _W_negative_sign;
};
char g_dot[] = ".";
char g_empty_s[] = "";
u16  g_wdot[] = {'.', 0};
u16  g_wempty[] = {0};
win_lconv g_lconv = {
    g_dot, g_empty_s, g_empty_s, g_empty_s, g_empty_s,
    g_empty_s, g_empty_s, g_empty_s, g_empty_s, g_empty_s,
    127, 127, 127, 127, 127, 127, 127, 127,
    g_wdot, g_wempty, g_wempty, g_wempty, g_wempty, g_wempty, g_wempty, g_wempty
};
char g_c_locale[] = "C";

void* TRT_GUEST_ABI crt_localeconv(void) { return &g_lconv; }
char* TRT_GUEST_ABI crt_setlocale(i32 cat, const char* loc) {
  (void)cat; (void)loc;
  return g_c_locale;
}

// ---------- time / environment --------------------------------------------
i64 TRT_GUEST_ABI crt__time64(i64* t) {
  i64 v = (i64)time(nullptr);
  if (t) *t = v;
  return v;
}
i32 TRT_GUEST_ABI crt_clock(void) { return (i32)clock(); }
void TRT_GUEST_ABI crt__tzset(void) {}

struct win_tm {
  i32 tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst;
};
#if defined(_WIN32)
__declspec(thread) win_tm t_gmtime_buf;
#else
__thread win_tm t_gmtime_buf;
#endif

// Ported from Wine dlls/msvcrt/time.c (_localtime64_s / _localtime64,
// wine-mirror/wine @ 42c95e676ec8), mapped to civil calendar math +
// bridge _timezone without host tzfile/localtime_r dependencies.
win_tm* TRT_GUEST_ABI crt__gmtime64(const i64* t) {
  if (!t) return nullptr;
  if (trt_crt_gmtime64_fill(t, (trt_crt_tm*)&t_gmtime_buf) != 0) return nullptr;
  return &t_gmtime_buf;
}

#if defined(_WIN32)
__declspec(thread) win_tm t_localtime_buf;
#else
__thread win_tm t_localtime_buf;
#endif

// Ported from Wine dlls/msvcrt/time.c (_localtime64, @ 42c95e676ec8).
win_tm* TRT_GUEST_ABI crt__localtime64(const i64* t) {
  int err = 0;
  if (trt_crt_localtime64_fill(t, (trt_crt_tm*)&t_localtime_buf, &err) != 0) {
    if (err) set_errno_from_host(err);
    return nullptr;
  }
  return &t_localtime_buf;
}

// Ported from Wine dlls/msvcrt/errno.c (__sys_nerr, @ 42c95e676ec8).
i32* TRT_GUEST_ABI crt___sys_nerr(void) { return &g_msvcrt_sys_nerr; }

// Ported from Wine dlls/msvcrt/misc.c (_encoded_null, @ 42c95e676ec8):
// returns EncodePointer(NULL) (0 under Tiramisu's identity encoder),
// which guest CRT startup stores in __onexitbegin/__onexitend.
void* TRT_GUEST_ABI crt__encoded_null(void) { return trt_crt_encoded_null(); }
// Ported from Wine dlls/msvcrt/except.c (__CppXcptFilter, @ 42c95e676ec8).
i32 TRT_GUEST_ABI crt___CppXcptFilter(u32 ex, void* ptrs) {
  return trt_crt_CppXcptFilter(ex, ptrs);
}

// type_info destructor (Wine dlls/msvcrt/cpp.c, @ 42c95e676ec8). The bridge
// does not own type_info names (they point into static data), so there is
// nothing to free — a no-op. Registered under both the x64 and x86 manglings.
void TRT_GUEST_ABI crt__type_info_dtor(void* self) { (void)self; }

// 32-bit std::exception object (MSVC 2010, 32-bit): vtable(4) _Mywhat(4)
// _Mydofree(1) pad(3) = 12 bytes. These carry the PE32 manglings in
// k_vc10_fns below (the x64 table carries the QEAA forms). The PE32 trap
// lane answers runtime calls through x86_crt_fileio.inc / special_import;
// these entries make the load-time bind succeed (Borderlands 2,
// telemetry host_fault 0xc0000005 tiramisu.exe+0x4dc811, 0.2.51.0).
struct vc10_exception32 {
  u32 vtbl;
  u32 what;
  u8 do_free;
  u8 pad[3];
};
static void* TRT_GUEST_ABI crt_exception_ctor_msg(void* self,
                                                  const char* const* msgp) {
  if (!self) return nullptr;
  vc10_exception32* e = (vc10_exception32*)self;
  e->vtbl = 0;
  e->what = (u32)(uintptr_t)(msgp ? *msgp : nullptr);
  e->do_free = 0;
  memset(e->pad, 0, sizeof(e->pad));
  return self;
}
static void* TRT_GUEST_ABI crt_exception_ctor_copy(void* self,
                                                   const void* other) {
  if (!self) return nullptr;
  if (other) memcpy(self, other, sizeof(vc10_exception32));
  else memset(self, 0, sizeof(vc10_exception32));
  return self;
}
static const char* TRT_GUEST_ABI crt_exception_what(void* self) {
  if (!self) return "Unknown exception";
  const char* w = (const char*)(uintptr_t)((vc10_exception32*)self)->what;
  return w ? w : "Unknown exception";
}
static void TRT_GUEST_ABI crt_exception_dtor(void* self) { (void)self; }


// Ported from Wine dlls/msvcrt/data.c (__p__* accessors, @ 42c95e676ec8).
i32* TRT_GUEST_ABI crt___p__fmode(void) { return &g_msvcrt_fmode; }
i32* TRT_GUEST_ABI crt___p__commode(void) { return &g_msvcrt_commode; }
char*** TRT_GUEST_ABI crt___p___initenv(void) { return &g_msvcrt_initenv; }
char*** TRT_GUEST_ABI crt___p__environ(void) { return &g_msvcrt_environ; }
char*** TRT_GUEST_ABI crt___p___argv(void) { return &g_msvcrt_argv; }
i32* TRT_GUEST_ABI crt___p___argc(void) { return &g_msvcrt_argc; }
char** TRT_GUEST_ABI crt___p__acmdln(void) {
  if (g_msvcrt_acmdln == g_prog_name) {
    typedef const char* (TRT_GUEST_ABI* pfn_GetCmdA)(void);
    if (auto fn = (pfn_GetCmdA)k32_sym("GetCommandLineA")) {
      const char* s = fn();
      if (s && s[0]) g_msvcrt_acmdln = const_cast<char*>(s);
    }
  }
  return &g_msvcrt_acmdln;
}
i32* TRT_GUEST_ABI crt___p__timezone(void) { return &g_msvcrt_timezone; }
i32* TRT_GUEST_ABI crt___p__daylight(void) { return &g_msvcrt_daylight; }
i32 TRT_GUEST_ABI crt___lconv_init(void) { return 0; }
i32 TRT_GUEST_ABI crt__pclose(void* stream) {
  (void)stream;
  set_errno_from_host(9); /* EBADF */
  return -1;
}
void* TRT_GUEST_ABI crt__wpopen(const u16* cmd, const u16* mode) {
  (void)cmd; (void)mode;
  set_errno_from_host(13); /* EACCES */
  return nullptr;
}
void* TRT_GUEST_ABI crt__popen(const char* cmd, const char* mode) {
  (void)cmd; (void)mode;
  set_errno_from_host(13); /* EACCES */
  return nullptr;
}
i64 TRT_GUEST_ABI crt_mktime(win_tm* tm_in) {
  int err = 0;
  i64 r = trt_crt_mktime64((trt_crt_tm*)tm_in, &err);
  if (err) set_errno_from_host(err);
  return r;
}
double TRT_GUEST_ABI crt_s4_strtod(const char* s, char** endp) {
  if (!s) { if (endp) *endp = nullptr; return 0.0; }
  return strtod(s, endp);
}
i32 TRT_GUEST_ABI crt__fpclass(double x) {
  u64 bits = 0;
  memcpy(&bits, &x, sizeof(bits));
  const bool neg = (bits >> 63) != 0;
  const u32 exp = (u32)((bits >> 52) & 0x7FFu);
  const u64 frac = bits & 0x000FFFFFFFFFFFFFull;
  if (exp == 0x7FFu) {
    if (frac == 0) return neg ? 0x0004 : 0x0200; /* _FPCLASS_NINF / _FPCLASS_PINF */
    return (frac & 0x0008000000000000ull) ? 0x0002 : 0x0001; /* QNAN / SNAN */
  }
  if (exp == 0) {
    if (frac == 0) return neg ? 0x0020 : 0x0040; /* _FPCLASS_NZ / _FPCLASS_PZ */
    return neg ? 0x0010 : 0x0080; /* _FPCLASS_ND / _FPCLASS_PD */
  }
  return neg ? 0x0008 : 0x0100; /* _FPCLASS_NN / _FPCLASS_PN */
}
char** TRT_GUEST_ABI crt___p__tzname(void) { return g_msvcrt_tzname; }

// Ported from Wine dlls/msvcrt/exit.c (__dllonexit, @ 42c95e676ec8).
void* TRT_GUEST_ABI crt___dllonexit(void* func, void*** start, void*** end) {
  if (!start || !*start || !end || !*end || *end < *start) return nullptr;
  ptrdiff_t count = *end - *start;
  if (count < 0 || count > (1 << 20)) return nullptr;
  size_t new_count = (size_t)count + 1u;
  void** tmp = (void**)crt_realloc(*start, new_count * sizeof(void*));
  if (!tmp) return nullptr;
  *start = tmp;
  *end = tmp + new_count;
  tmp[new_count - 1u] = func;
  return func;
}

i32 TRT_GUEST_ABI crt_abs(i32 x) { return trt_crt_abs(x); }
i32 TRT_GUEST_ABI crt_labs(i32 x) { return trt_crt_labs(x); }
i32 TRT_GUEST_ABI crt__ftol(double x) { return trt_crt_ftol_val(x); }

// x87 compiler helpers (_CI*): Wine dlls/msvcrt/math.c. Real
// implementations (host libm, Win64 ABI: double in XMM0, out XMM0; two
// args in XMM0/XMM1). The PE32 trap answers these first at call time
// (x86_handle_ci_math in x86_bridge.cpp); these exist so the static
// import scan resolves them instead of binding NAMED GAPs (Undertale,
// GameMaker PE32, telemetry 2026-12-08).
double TRT_GUEST_ABI crt__CIexp(double x) { return exp(x); }
double TRT_GUEST_ABI crt__CIlog(double x) { return log(x); }
double TRT_GUEST_ABI crt__CIatan(double x) { return atan(x); }
double TRT_GUEST_ABI crt__CIcos(double x) { return cos(x); }
double TRT_GUEST_ABI crt__CIasin(double x) { return asin(x); }
double TRT_GUEST_ABI crt__CIsin(double x) { return sin(x); }
double TRT_GUEST_ABI crt__CIacos(double x) { return acos(x); }
double TRT_GUEST_ABI crt__CIsqrt(double x) { return sqrt(x); }
double TRT_GUEST_ABI crt__CIpow(double x, double y) { return pow(x, y); }
double TRT_GUEST_ABI crt__CIatan2(double y, double x) { return atan2(y, x); }
double TRT_GUEST_ABI crt__CIfmod(double x, double y) { return fmod(x, y); }

u64 TRT_GUEST_ABI crt_strftime(char* buf, u64 maxsz, const char* fmt,
                               const win_tm* wt) {
  if (!buf || !maxsz || !fmt || !wt) return 0;
  struct tm t;
  memset(&t, 0, sizeof(t));
  t.tm_sec = wt->tm_sec; t.tm_min = wt->tm_min; t.tm_hour = wt->tm_hour;
  t.tm_mday = wt->tm_mday; t.tm_mon = wt->tm_mon; t.tm_year = wt->tm_year;
  t.tm_wday = wt->tm_wday; t.tm_yday = wt->tm_yday; t.tm_isdst = wt->tm_isdst;
  return (u64)strftime(buf, (size_t)maxsz, fmt, &t);
}

u64 TRT_GUEST_ABI crt_wcsftime(u16* buf, u64 maxsz, const u16* fmt,
                               const win_tm* wt) {
  if (!buf || !maxsz || !fmt || !wt) return 0;
  char f8[256], out8[512];
  u16_to_ascii(fmt, f8, sizeof(f8));
  u64 r = crt_strftime(out8, sizeof(out8), f8, wt);
  if (r == 0) { buf[0] = 0; return 0; }
  u64 i = 0;
  for (; i < maxsz - 1 && out8[i]; ++i) buf[i] = (u16)(u8)out8[i];
  buf[i] = 0;
  return i;
}

struct env_cache_entry { char key[128]; char val[1024]; bool used; };
env_cache_entry g_env_cache[64];

char* TRT_GUEST_ABI crt_getenv(const char* name) {
  if (!name) return nullptr;
  auto fn = (pfn_GetEnvA)k32_sym("GetEnvironmentVariableA");
  if (!fn) return nullptr;
  char tmp[1024];
  u32 n = fn(name, tmp, sizeof(tmp));
  if (n == 0 || n >= sizeof(tmp)) return nullptr;
  file_lock();
  int slot = -1;
  for (int i = 0; i < 64; ++i) {
    if (g_env_cache[i].used && strcmp(g_env_cache[i].key, name) == 0) {
      slot = i;
      break;
    }
    if (!g_env_cache[i].used && slot < 0) slot = i;
  }
  if (slot < 0) slot = 0;
  g_env_cache[slot].used = true;
  snprintf(g_env_cache[slot].key, sizeof(g_env_cache[slot].key), "%s", name);
  snprintf(g_env_cache[slot].val, sizeof(g_env_cache[slot].val), "%s", tmp);
  char* res = g_env_cache[slot].val;
  file_unlock();
  return res;
}

i32 TRT_GUEST_ABI crt__putenv_s(const char* name, const char* val) {
  if (!name) { set_errno_from_host(EINVAL); return EINVAL; }
  if (auto fn = (pfn_SetEnvA)k32_sym("SetEnvironmentVariableA")) {
    return fn(name, val) ? 0 : EINVAL;
  }
  return EINVAL;
}

// ---------- math / sort / rand --------------------------------------------
double TRT_GUEST_ABI crt_acos(double x)  { return acos(x); }
double TRT_GUEST_ABI crt_asin(double x)  { return asin(x); }
double TRT_GUEST_ABI crt_atan(double x)  { return atan(x); }
double TRT_GUEST_ABI crt_ceil(double x)  { return ceil(x); }
double TRT_GUEST_ABI crt_cosh(double x)  { return cosh(x); }
double TRT_GUEST_ABI crt_log10(double x) { return log10(x); }
float TRT_GUEST_ABI crt_log10f(float x) { return log10f(x); }
double TRT_GUEST_ABI crt_sinh(double x)  { return sinh(x); }
double TRT_GUEST_ABI crt_tan(double x)   { return tan(x); }
double TRT_GUEST_ABI crt_tanh(double x)  { return tanh(x); }
double TRT_GUEST_ABI crt__hypot(double x, double y) { return hypot(x, y); }
double TRT_GUEST_ABI crt__nextafter(double x, double y) { return nextafter(x, y); }

u32 g_rand_seed = 1;
void TRT_GUEST_ABI crt_srand(u32 s) { g_rand_seed = s; }
i32  TRT_GUEST_ABI crt_rand(void) {
  g_rand_seed = g_rand_seed * 214013u + 2531011u;
  return (i32)((g_rand_seed >> 16) & 0x7FFFu);
}
// run391 (OnyxSchool): rand_s is a real CSPRNG fill (shared
// trt_csprng_fill), EINVAL on a null out pointer.
extern "C" void trt_csprng_fill(u8* out, u32 len);
static i32 TRT_GUEST_ABI crt_rand_s(u32* out) {
  if (!out) { set_errno_from_host(EINVAL); return EINVAL; }
  trt_csprng_fill((u8*)out, 4);
  return 0;
}

typedef i32 (TRT_GUEST_ABI* pfn_cmp)(const void*, const void*);

void swap_bytes(u8* a, u8* b, u64 sz) {
  for (u64 i = 0; i < sz; ++i) { u8 t = a[i]; a[i] = b[i]; b[i] = t; }
}

void TRT_GUEST_ABI crt_qsort(void* base, u64 n, u64 sz, void* cmp_fn) {
  if (!base || n < 2 || sz == 0 || !cmp_fn) return;
  auto cmp = (pfn_cmp)cmp_fn;
  u8* b = (u8*)base;
  // Heapsort guarantees O(N log N) worst-case without unbounded recursion.
  for (u64 start = n / 2; start-- > 0;) {
    u64 root = start;
    while (root * 2 + 1 < n) {
      u64 child = root * 2 + 1;
      if (child + 1 < n && cmp(b + child * sz, b + (child + 1) * sz) < 0)
        ++child;
      if (cmp(b + root * sz, b + child * sz) >= 0) break;
      swap_bytes(b + root * sz, b + child * sz, sz);
      root = child;
    }
  }
  for (u64 end = n - 1; end > 0; --end) {
    swap_bytes(b, b + end * sz, sz);
    u64 root = 0;
    while (root * 2 + 1 < end) {
      u64 child = root * 2 + 1;
      if (child + 1 < end && cmp(b + child * sz, b + (child + 1) * sz) < 0)
        ++child;
      if (cmp(b + root * sz, b + child * sz) >= 0) break;
      swap_bytes(b + root * sz, b + child * sz, sz);
      root = child;
    }
  }
}

void* TRT_GUEST_ABI crt_bsearch(const void* key, const void* base, u64 n,
                                u64 sz, void* cmp_fn) {
  if (!key || !base || !n || !sz || !cmp_fn) return nullptr;
  auto cmp = (pfn_cmp)cmp_fn;
  const u8* b = (const u8*)base;
  u64 lo = 0, hi = n;
  while (lo < hi) {
    u64 mid = lo + (hi - lo) / 2;
    const void* elem = b + mid * sz;
    i32 c = cmp(key, elem);
    if (c == 0) return (void*)elem;
    if (c < 0) hi = mid;
    else lo = mid + 1;
  }
  return nullptr;
}

void* TRT_GUEST_ABI crt_signal(i32 sig, void* fn) {
  if (sig < 0 || sig >= 32) { set_errno_from_host(EINVAL); return (void*)(uintptr_t)-1; }
  void* prev = g_sig_handlers[sig];
  g_sig_handlers[sig] = fn;
  return prev;
}

// Run 417 (Syberia): raise(). SIG_IGN returns 0; a registered guest handler
// is invoked with the signal number (PE64 guest fn, guest ABI); the default
// action for the MSVC signals terminates the process, like abort().
i32 TRT_GUEST_ABI crt_raise(i32 sig) {
  if (sig < 0 || sig >= 32) { set_errno_from_host(EINVAL); return -1; }
  void* h = g_sig_handlers[sig];
  if (h == (void*)(uintptr_t)1) return 0;  // SIG_IGN
  if (h) {
    ((void (TRT_GUEST_ABI*)(i32))h)(sig);
    return 0;
  }
  char line[64];
  snprintf(line, sizeof(line), "msvcrt: raise(%d) default action -> ExitProcess(3)", sig);
  trt_core_log(line);
  crt_exit_via(3, CRT_GUEST_CALLER(), "raise");
  return 0;
}

// .235 FIX: long-path fopen retry (vfs.cpp) -- the shader-cache file
// opens land here (CRT funnel), not in CreateFileW (0 witness hits
// in .234). Declared here, not in trt.h (breadth-agent-owned).
extern "C" FILE* trt_vfs_fopen_retry(const char* host, const char* mode);

// ---------- __builtin_ms_va_list formatting -------------------------------
#if defined(_WIN32)
typedef va_list ms_va_list;
#  define ms_va_start(ap, last) va_start(ap, last)
#  define ms_va_arg(ap, type)   va_arg(ap, type)
#  define ms_va_end(ap)         va_end(ap)
#else
typedef __builtin_ms_va_list ms_va_list;
#  define ms_va_start(ap, last) __builtin_ms_va_start(ap, last)
#  define ms_va_arg(ap, type)   va_arg(ap, type)
#  define ms_va_end(ap)         __builtin_ms_va_end(ap)
#endif

// ---------- FILE* / VFS I/O -----------------------------------------------
FILE* open_vfs_os_stream(const char* p8, const u16* p16, const char* m,
                         int* host_fd_out, int* err_out) {
  if ((!p8 && !p16) || !m || !m[0]) {
    if (err_out) *err_out = EINVAL;
    return nullptr;
  }
  const bool wr = mode_writes(m);
  char host[1024];
  resolve_guest_path(p8, p16, wr, host, sizeof(host));
  if (wr) {
    trt_vfs_ensure_parents(host);
    // Copy-on-write when opening existing Z: file with r+ / a / a+
    if ((m[0] == 'r' || m[0] == 'a') && trt_vfs_stat(host, nullptr, nullptr) != 0) {
      char ro[1024];
      int is_dir = 0;
      if (resolve_guest_path(p8, p16, false, ro, sizeof(ro)) &&
          strcmp(ro, host) != 0 && trt_vfs_stat(ro, &is_dir, nullptr) == 0 && !is_dir) {
        FILE* in = fopen(ro, "rb");
        if (in) {
          FILE* cp = fopen(host, "wb");
          if (cp) {
            char cbuf[16384];
            size_t n;
            while ((n = fread(cbuf, 1, sizeof(cbuf), in)) > 0) fwrite(cbuf, 1, n, cp);
            fclose(cp);
          }
          fclose(in);
        }
      }
    }
  }
  FILE* osf = trt_vfs_fopen_retry(host, m);
  if (!osf) {
    if (err_out) *err_out = errno;
    return nullptr;
  }
  if (wr) {
    if (p16) trt_vfs_mark_z_deleted_utf16(p16, 0, 0);
    else if (p8) {
      u16 wtmp[512];
      ascii_to_u16(p8, wtmp, 512);
      trt_vfs_mark_z_deleted_utf16(wtmp, 0, 0);
    }
  }
#ifdef _WIN32
  int fd = ::_fileno(osf);
#else
  int fd = fileno(osf);
#endif
  if (host_fd_out) *host_fd_out = fd;
  return osf;
}

msvcrt_FILE* open_vfs_file(const char* p8, const u16* p16, const char* m) {
  int fd = -1;
  int err = 0;
  FILE* osf = open_vfs_os_stream(p8, p16, m, &fd, &err);
  if (!osf) {
    set_errno_from_host(err ? err : ENOENT);
    return nullptr;
  }
  i32 tmode = 0x4000;
  if (m && strchr(m, 'b')) tmode = 0x8000;
  const int slot = alloc_file_slot(osf, fd, tmode);
  if (slot < 0) {
    fclose(osf);
    set_errno_from_host(EMFILE);
    return nullptr;
  }
  return &g_files[slot];
}

void* TRT_GUEST_ABI crt_fopen(const char* p, const char* m) {
  return open_vfs_file(p, nullptr, m);
}
// Wine dlls/msvcrt/file.c, fopen_s (42c95e676ec8).
static i32 TRT_GUEST_ABI crt_fopen_s(void** out, const char* path, const char* mode) {
  if (!out) return set_errno_from_host(EINVAL);
  *out = nullptr;
  if (!path || !mode || !mode[0] || !strchr("rwa", mode[0])) return set_errno_from_host(EINVAL);
  *out = crt_fopen(path, mode);
  return *out ? 0 : t_msvcrt_errno;
}

void* TRT_GUEST_ABI crt__wfopen(const u16* p, const u16* m) {
  char m8[32];
  u16_to_ascii(m, m8, sizeof(m8));
  return open_vfs_file(nullptr, p, m8);
}
i32 TRT_GUEST_ABI crt__wfopen_s(void** out, const u16* p, const u16* m) {
  if (!out) return EINVAL;
  *out = crt__wfopen(p, m);
  return *out ? 0 : (t_msvcrt_errno ? t_msvcrt_errno : ENOENT);
}

void* TRT_GUEST_ABI crt__wfsopen(const u16* p, const u16* m, i32 shflag) {
  (void)shflag;
  return crt__wfopen(p, m);
}

struct owned_file {
  FILE* stream = nullptr;
  int fd = -1;
};

owned_file take_file_slot_locked(int slot) {
  if (slot < 0 || slot >= k_max_files) return {};
  const owned_file result{g_os_files[slot], g_os_fds[slot]};
  g_os_files[slot] = nullptr;
  g_os_fds[slot] = -1;
  g_files[slot] = {};
  return result;
}

int close_host_fd(int fd) {
#ifdef _WIN32
  return ::_close(fd);
#else
  return close(fd);
#endif
}

i32 TRT_GUEST_ABI crt_freopen_s(void** out, const char* p, const char* m, void* gf) {
  if (!out) return set_errno_from_host(EINVAL);
  *out = nullptr;
  if (!p || !m || !m[0] || !strchr("rwa", m[0])) return set_errno_from_host(EINVAL);
  const bool wr = mode_writes(m);
  char host[1024];
  resolve_guest_path(p, nullptr, wr, host, sizeof(host));
  if (wr) trt_vfs_ensure_parents(host);
  file_lock();
  init_files_locked();
  const int slot = file_slot_of(gf);
  if (slot < 0) {
    file_unlock();
    return set_errno_from_host(EBADF);
  }
  // freopen closes the old stream even if opening the new path fails.
  FILE* nf = freopen(host, m, g_os_files[slot]);
  if (!nf) {
    const int error = errno;
    take_file_slot_locked(slot);
    file_unlock();
    return set_errno_from_host(error);
  }
#ifdef _WIN32
  const int fd = _fileno(nf);
#else
  const int fd = fileno(nf);
#endif
  set_file_slot_locked(slot, nf, fd);
  file_unlock();
  *out = gf;
  return 0;
}

i32 TRT_GUEST_ABI crt_fclose(void* gf) {
  file_lock();
  init_files_locked();
  const int slot = file_slot_of(gf);
  FILE* osf = slot >= 3 ? take_file_slot_locked(slot).stream : nullptr;
  file_unlock();
  if (!osf) return EOF;
  int err = 0;
  const int r = trt_crt_close_host(osf, -1, &err);
  if (r != 0 && err) set_errno_from_host(err);
  return r;
}

i32 TRT_GUEST_ABI crt__dup(i32 fd) {
  file_lock();
  init_files_locked();
  int host_fd = -1;
  if (fd >= 0 && fd < k_max_files) {
    host_fd = g_os_fds[fd];
    if (host_fd < 0 && g_os_files[fd]) host_fd = fileno(g_os_files[fd]);
  }
  file_unlock();
  if (host_fd < 0) {
    set_errno_from_host(EBADF);
    return -1;
  }
#if defined(_WIN32)
  int new_host = ::_dup(host_fd);
#else
  int new_host = ::dup(host_fd);
#endif
  if (new_host < 0) {
    set_errno_from_host(errno ? errno : EBADF);
    return -1;
  }
  file_lock();
  init_files_locked();
  int slot = -1;
  for (int i = 3; i < k_max_files; ++i) {
    if (!g_os_files[i] && g_os_fds[i] < 0) {
      g_os_fds[i] = new_host;
      g_os_files[i] = nullptr;
      slot = i;
      break;
    }
  }
  file_unlock();
  if (slot < 0) {
    close_host_fd(new_host);
    set_errno_from_host(EMFILE);
    return -1;
  }
  return slot;
}

i32 TRT_GUEST_ABI crt__close(i32 fd) {
  file_lock();
  init_files_locked();
  const owned_file file = fd >= 3 ? take_file_slot_locked(fd) : owned_file{};
  file_unlock();
  if (file.fd < 0) {
    set_errno_from_host(EBADF);
    return -1;
  }
  int err = 0;
  const int result = trt_crt_close_host(file.stream, file.fd, &err);
  if (result != 0 && err) set_errno_from_host(err);
  return result;
}

u64 TRT_GUEST_ABI crt_fread(void* ptr, u64 sz, u64 nm, void* gf) {
  int slot = -1;
  FILE* osf = os_file_of(gf, &slot);
  if (!osf || !ptr || sz == 0 || nm == 0) return 0;
  if (slot == 0) {
    if (sz > ~0ULL / nm) return 0;
    const u64 got = std_stream_read_stdin(ptr, sz * nm);
    return got / sz;
  }
  if (slot == 1 || slot == 2) return 0;  // output streams are not readable
  return (u64)fread(ptr, (size_t)sz, (size_t)nm, osf);
}
u64 TRT_GUEST_ABI crt_fwrite(const void* ptr, u64 sz, u64 nm, void* gf) {
  int slot = -1;
  FILE* osf = os_file_of(gf, &slot);
  if (!osf) return 0;
  if (slot == 1 || slot == 2) {
    if (!ptr || sz == 0 || nm == 0) return 0;
    if (sz > ~0ULL / nm) return 0;
    const u64 wrote = std_stream_write(slot, ptr, sz * nm);
    return wrote / sz;
  }
  if (slot == 0) return 0;  // stdin is read-only
  return (u64)fwrite(ptr, (size_t)sz, (size_t)nm, osf);
}
i32 TRT_GUEST_ABI crt_fflush(void* gf) {
  if (!gf) return fflush(nullptr);
  int slot = -1;
  FILE* osf = os_file_of(gf, &slot);
  if (!osf) return EOF;
  if (slot >= 0 && slot <= 2) return 0;  // synthetic stdio is unbuffered
  return fflush(osf);
}
i32 TRT_GUEST_ABI crt_feof(void* gf) {
  int slot = -1;
  FILE* osf = os_file_of(gf, &slot);
  if (!osf) return 1;
  if (slot == 0) return t_stdin_eof ? 1 : 0;
  return feof(osf);
}
i32 TRT_GUEST_ABI crt_ferror(void* gf) {
  int slot = -1;
  FILE* osf = os_file_of(gf, &slot);
  if (!osf) return 1;
  if (slot >= 0 && slot <= 2) return 0;
  return ferror(osf);
}
void TRT_GUEST_ABI crt_clearerr(void* gf) {
  int slot = -1;
  FILE* osf = os_file_of(gf, &slot);
  if (!osf) return;
  if (slot == 0) { t_stdin_eof = false; return; }
  if (slot == 1 || slot == 2) return;
  clearerr(osf);
}

i32 TRT_GUEST_ABI crt_fseek(void* gf, i32 off, i32 whence) {
  FILE* osf = os_file_of(gf);
  return osf ? fseek(osf, off, whence) : -1;
}
i32 TRT_GUEST_ABI crt_ftell(void* gf) {
  FILE* osf = os_file_of(gf);
  return osf ? (i32)ftell(osf) : -1;
}
void TRT_GUEST_ABI crt_rewind(void* gf) {
  if (FILE* osf = os_file_of(gf)) rewind(osf);
}
i32 TRT_GUEST_ABI crt_fgetpos(void* gf, i64* pos) {
  FILE* osf = os_file_of(gf);
  if (!osf || !pos) return -1;
#ifdef _WIN32
  *pos = _ftelli64(osf);
#else
  *pos = (i64)ftello(osf);
#endif
  return (*pos < 0) ? -1 : 0;
}
i32 TRT_GUEST_ABI crt_fsetpos(void* gf, const i64* pos) {
  FILE* osf = os_file_of(gf);
  if (!osf || !pos) return -1;
#ifdef _WIN32
  return _fseeki64(osf, *pos, SEEK_SET);
#else
  return fseeko(osf, (off_t)*pos, SEEK_SET);
#endif
}
i64 TRT_GUEST_ABI crt__ftelli64(void* gf) {
  FILE* osf = os_file_of(gf);
  if (!osf) return -1;
#ifdef _WIN32
  return (i64)_ftelli64(osf);
#else
  return (i64)ftello(osf);
#endif
}
i32 TRT_GUEST_ABI crt__fseeki64(void* gf, i64 off, i32 whence) {
  FILE* osf = os_file_of(gf);
  if (!osf) return -1;
#ifdef _WIN32
  return _fseeki64(osf, off, whence);
#else
  return fseeko(osf, (off_t)off, whence);
#endif
}
char* TRT_GUEST_ABI crt_fgets(char* s, i32 n, void* gf) {
  int slot = -1;
  FILE* osf = os_file_of(gf, &slot);
  if (!osf) return nullptr;
  if (slot == 0) {
    if (!s || n <= 0) return nullptr;
    int i = 0;
    while (i + 1 < n) {
      const int ch = synth_stdin_getc();
      if (ch == EOF) {
        if (i == 0) return nullptr;
        break;
      }
      s[i++] = (char)ch;
      if (ch == '\n') break;
    }
    s[i] = 0;
    return s;
  }
  return fgets(s, n, osf);
}
// Ported from Wine dlls/msvcrt/file.c (fgetc, wine-mirror/wine @ 42c95e676ec8).
i32 TRT_GUEST_ABI crt_fgetc(void* gf) {
  int slot = -1;
  FILE* osf = os_file_of(gf, &slot);
  if (!osf) return EOF;
  if (slot == 0) return synth_stdin_getc();
  return fgetc(osf);
}
i32 TRT_GUEST_ABI crt_getc(void* gf) {
  return crt_fgetc(gf);
}
// Run 102 (Umineko os-fallback): the legacy buffer-refill pair the old
// getc/putc macros call when the inline buffer empties/fills.
i32 TRT_GUEST_ABI crt_fputc(i32 c, void* gf);
i32 TRT_GUEST_ABI crt__filbuf(void* gf) { return crt_fgetc(gf); }
i32 TRT_GUEST_ABI crt__flsbuf(i32 c, void* gf) { return crt_fputc(c, gf); }
i32 TRT_GUEST_ABI crt_ungetc(i32 c, void* gf) {
  int slot = -1;
  FILE* osf = os_file_of(gf, &slot);
  if (!osf) return EOF;
  if (slot == 0) {
    t_stdin_pushback = (u8)c;
    t_stdin_eof = false;
    return (u8)c;
  }
  return ungetc(c, osf);
}
i32 TRT_GUEST_ABI crt_fputc(i32 c, void* gf) {
  int slot = -1;
  FILE* osf = os_file_of(gf, &slot);
  if (!osf) return EOF;
  if (slot == 1 || slot == 2) {
    const unsigned char ch = (unsigned char)c;
    return std_stream_write(slot, &ch, 1) == 1 ? (u8)c : EOF;
  }
  return fputc(c, osf);
}
i32 TRT_GUEST_ABI crt_putc(i32 c, void* gf) { return crt_fputc(c, gf); }
i32 TRT_GUEST_ABI crt_putchar(i32 c) { return crt_fputc(c, &g_files[1]); }
i32 TRT_GUEST_ABI crt_fputs(const char* s, void* gf) {
  int slot = -1;
  FILE* osf = os_file_of(gf, &slot);
  if (!osf || !s) return EOF;
  if (slot == 1 || slot == 2) {
    const u64 n = (u64)strlen(s);
    if (n == 0) return 0;
    return std_stream_write(slot, s, n) == n ? 0 : EOF;
  }
  return fputs(s, osf);
}
i32 TRT_GUEST_ABI crt_puts(const char* s) {
  if (!s) return EOF;
  if (crt_fputs(s, &g_files[1]) == EOF) return EOF;
  return crt_fputc('\n', &g_files[1]) == EOF ? EOF : 0;
}
i32 TRT_GUEST_ABI crt_getwc(void* gf) {
  int slot = -1;
  FILE* osf = os_file_of(gf, &slot);
  if (!osf) return 0xFFFF;
  int b0 = (slot == 0) ? synth_stdin_getc() : fgetc(osf);
  if (b0 == EOF) return 0xFFFF;
  int b1 = (slot == 0) ? synth_stdin_getc() : fgetc(osf);
  if (b1 == EOF) return 0xFFFF;
  return (b1 << 8) | b0;
}
i32 TRT_GUEST_ABI crt_fputwc(u16 c, void* gf) {
  int slot = -1;
  FILE* osf = os_file_of(gf, &slot);
  if (!osf) return 0xFFFF;
  if (slot == 1 || slot == 2) {
    char buf[4];
    u32 n = 0;
    const u32 cp = c;
    if (cp < 0x80) {
      buf[n++] = (char)cp;
    } else if (cp < 0x800) {
      buf[n++] = (char)(0xC0 | (cp >> 6));
      buf[n++] = (char)(0x80 | (cp & 0x3F));
    } else {
      buf[n++] = (char)(0xE0 | (cp >> 12));
      buf[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
      buf[n++] = (char)(0x80 | (cp & 0x3F));
    }
    return std_stream_write(slot, buf, n) == n ? (i32)c : 0xFFFF;
  }
  u8 buf[2] = {(u8)(c & 0xFF), (u8)(c >> 8)};
  return fwrite(buf, 1, 2, osf) == 2 ? (i32)c : 0xFFFF;
}
i32 TRT_GUEST_ABI crt_putwc(u16 c, void* gf) { return crt_fputwc(c, gf); }
i32 TRT_GUEST_ABI crt_ungetwc(u16 c, void* gf) {
  int slot = -1;
  FILE* osf = os_file_of(gf, &slot);
  if (!osf) return 0xFFFF;
  if (slot == 0) {
    t_stdin_pushback = (u8)(c & 0xFF);
    t_stdin_eof = false;
    return c;
  }
  ungetc((int)(c >> 8), osf);
  ungetc((int)(c & 0xFF), osf);
  return c;
}
void TRT_GUEST_ABI crt_setbuf(void* gf, char* buf) {
  int slot = -1;
  FILE* osf = os_file_of(gf, &slot);
  if (!osf) return;
  if (slot >= 0 && slot <= 2) return;  // synthetic stdio: no buffering
  setbuf(osf, buf);
}
i32 TRT_GUEST_ABI crt_setvbuf(void* gf, char* buf, i32 mode, u64 sz) {
  int slot = -1;
  FILE* osf = os_file_of(gf, &slot);
  if (!osf) return -1;
  if (slot >= 0 && slot <= 2) return 0;
  return setvbuf(osf, buf, mode, (size_t)sz);
}
i32 TRT_GUEST_ABI crt_remove(const char* path) {
  if (!path) { set_errno_from_host(EINVAL); return -1; }
  u16 w[512];
  ascii_to_u16(path, w, 512);
  u32 werr = 0;
  if (trt_vfs_delete_file_utf16(w, &werr) == 0) {
    // On Z: with no C: overlay, delete only records a whiteout that reads do
    // not consult, so the base file stays visible. Remove it directly so
    // unlink/remove really make the file disappear.
    char host[1024];
    resolve_guest_path(path, nullptr, false, host, sizeof(host));
    #ifdef _WIN32
    if (_access(host, 0) == 0) ::remove(host);
#else
    if (access(host, F_OK) == 0) ::remove(host);
#endif
    return 0;
  }
  set_errno_from_host(werr == 5 ? EACCES : ENOENT);
  return -1;
}
void TRT_GUEST_ABI crt_perror(const char* s) {
  char msg[256];
  snprintf(msg, sizeof(msg), "msvcrt: perror: %s: %s", s ? s : "",
           strerror(t_msvcrt_errno));
  trt_core_log(msg);
}

i32 TRT_GUEST_ABI crt__fileno(void* gf) {
  file_lock();
  init_files_locked();
  int slot = file_slot_of(gf);
  int res = (slot >= 0) ? slot : -1;
  file_unlock();
  return res;
}
void* TRT_GUEST_ABI crt__fdopen(i32 gfd, const char* m) {
  if (gfd < 0 || !m || !m[0] || !strchr("rwa", m[0])) {
    set_errno_from_host(gfd < 0 ? EBADF : EINVAL);
    return nullptr;
  }
  file_lock();
  init_files_locked();
  const bool tracked = gfd < k_max_files && g_os_fds[gfd] >= 0;
  const int hfd = tracked ? g_os_fds[gfd] : gfd;
  // Preserve native low-level CRT interop while keeping one stream owner per
  // descriptor. A tracked descriptor keeps its guest number on fdopen.
  for (int i = 0; i < k_max_files; ++i) {
    if (g_os_fds[i] == hfd && (i != gfd || g_os_files[i])) {
      file_unlock();
      set_errno_from_host(EINVAL);
      return nullptr;
    }
  }
  const int slot = tracked ? gfd : free_file_slot_locked();
  if (slot < 0) {
    file_unlock();
    set_errno_from_host(EMFILE);
    return nullptr;
  }
  int err = 0;
  FILE* f = trt_crt_fdopen_host(hfd, m, &err);
  const i32 prev_tmode = tracked ? g_os_textmode[gfd] : 0x8000;
  if (f) set_file_slot_locked(slot, f, hfd, strchr(m, 'b') ? 0x8000 : prev_tmode);
  else if (err) set_errno_from_host(err);
  file_unlock();
  return f ? &g_files[slot] : nullptr;
}
i32 TRT_GUEST_ABI crt__read(i32 gfd, void* buf, u32 cnt) {
  if (gfd == 0) {
    if (!buf && cnt) { set_errno_from_host(EINVAL); return -1; }
    const u64 got = std_stream_read_stdin(buf, cnt);
    return (got > 0x7FFFFFFFULL) ? 0x7FFFFFFF : (i32)got;
  }
  int err = 0;
  const i32 n = trt_crt_read_host(host_fd_of(gfd), buf, cnt, &err);
  if (n < 0 && err) set_errno_from_host(err);
  return n;
}
i32 TRT_GUEST_ABI crt__write(i32 gfd, const void* buf, u32 cnt) {
  if (gfd == 1 || gfd == 2) {
    if (!buf && cnt) { set_errno_from_host(EINVAL); return -1; }
    if (cnt == 0) return 0;
    if (std_stream_write(gfd, buf, cnt) != cnt) {
      set_errno_from_host(EIO);
      return -1;
    }
    return (i32)cnt;
  }
  int err = 0;
  const i32 n = trt_crt_write_host(host_fd_of(gfd), buf, cnt, &err);
  if (n < 0 && err) set_errno_from_host(err);
  return n;
}
i64 TRT_GUEST_ABI crt__lseeki64(i32 gfd, i64 off, i32 origin) {
  int err = 0;
  const i64 offset = trt_crt_lseeki64_host(host_fd_of(gfd), off, origin, &err);
  if (offset < 0 && err) set_errno_from_host(err);
  return offset;
}
i64 TRT_GUEST_ABI crt__telli64(i32 gfd) {
  return crt__lseeki64(gfd, 0, SEEK_CUR);
}
// Ported from Wine dlls/msvcrt/file.c (_filelength, wine-mirror/wine @ 42c95e676ec8).
i32 TRT_GUEST_ABI crt__filelength(i32 gfd) {
  int err = 0;
  const i32 len = trt_crt_filelength_host(host_fd_of(gfd), &err);
  if (len < 0 && err) set_errno_from_host(err);
  return len;
}
// Ported from Wine dlls/msvcrt/file.c (_setmode, wine-mirror/wine @ 42c95e676ec8).
i32 TRT_GUEST_ABI crt__setmode(i32 gfd, i32 mode) {
  if (!trt_crt_valid_setmode(mode)) {
    set_errno_from_host(EINVAL);
    return -1;
  }
  file_lock();
  init_files_locked();
  if (gfd < 0 || gfd >= k_max_files || g_os_fds[gfd] < 0) {
    file_unlock();
    set_errno_from_host(EBADF);
    return -1;
  }
  const i32 prev = g_os_textmode[gfd];
#ifdef _WIN32
  if (::_setmode(g_os_fds[gfd], mode) < 0) {
    const int err = errno;
    file_unlock();
    set_errno_from_host(err);
    return -1;
  }
#endif
  g_os_textmode[gfd] = mode;
  file_unlock();
  return prev;
}
// Ported from Wine dlls/msvcrt/file.c (_open / _sopen_dispatch, wine-mirror/wine @ 42c95e676ec8).
i32 TRT_GUEST_ABI crt__open(const char* path, i32 oflags, ...) {
  i32 pmode = 0;
  if (oflags & 0x0100) {
    ms_va_list ap;
    ms_va_start(ap, oflags);
    pmode = ms_va_arg(ap, i32);
    ms_va_end(ap);
  }
  i32 tmode = 0x8000;
  int err = 0;
  const int hfd = trt_crt_open_vfs_fd(path, oflags, pmode, &tmode, &err);
  if (hfd < 0) {
    set_errno_from_host(err ? err : ENOENT);
    return -1;
  }
  const int slot = alloc_file_slot(nullptr, hfd, tmode);
  if (slot < 0) {
    trt_crt_close_host(nullptr, hfd, nullptr);
    set_errno_from_host(EMFILE);
    return -1;
  }
  return slot;
}
i64 TRT_GUEST_ABI crt__filelengthi64(i32 gfd) {
  int hfd = host_fd_of(gfd);
  if (hfd < 0) return -1;
#ifdef _WIN32
  struct _stat64 st;
  if (_fstat64(hfd, &st) != 0) return -1;
#else
  struct stat st;
  if (fstat(hfd, &st) != 0) return -1;
#endif
  return (i64)st.st_size;
}
i32 TRT_GUEST_ABI crt__chsize(i32 gfd, i32 size) {
  int hfd = host_fd_of(gfd);
  if (hfd < 0) return -1;
#ifdef _WIN32
  return _chsize(hfd, size);
#else
  return ftruncate(hfd, (off_t)size);
#endif
}
i32 TRT_GUEST_ABI crt__fstat(i32 gfd, win64_stat32* out) {
  int hfd = host_fd_of(gfd);
  if (hfd < 0 || !out) return -1;
#ifdef _WIN32
  struct _stat64 st;
  if (_fstat64(hfd, &st) != 0) { set_errno_from_host(errno); return -1; }
#else
  struct stat st;
  if (fstat(hfd, &st) != 0) { set_errno_from_host(errno); return -1; }
#endif
  memset(out, 0, sizeof(*out));
  out->st_mode = (u16)st.st_mode;
  out->st_nlink = (i16)st.st_nlink;
  out->st_size = (i32)st.st_size;
  out->w_atime = (i32)st.st_atime;
  out->w_mtime = (i32)st.st_mtime;
  out->w_ctime = (i32)st.st_ctime;
  return 0;
}
i32 TRT_GUEST_ABI crt__fstat64(i32 gfd, win64_stat64* out) {
  static_assert(sizeof(win64_stat64) == sizeof(trt_crt_stat64), "stat64 layout");
  int err = 0;
  const i32 rc = trt_crt_fstat64_host(host_fd_of(gfd),
                                      reinterpret_cast<trt_crt_stat64*>(out), &err);
  if (rc != 0 && err) set_errno_from_host(err);
  return rc;
}
i32 TRT_GUEST_ABI crt__open_osfhandle(i64 osfhandle, i32 flags) {
  if (osfhandle == -10 || osfhandle == -11 || osfhandle == -12) {
    return (i32)(-osfhandle - 10);
  }
  const int access = flags & 3;
  if (access == 3) {
    set_errno_from_host(EINVAL);
    return -1;
  }
  const int fd = trt_file_dup_host_fd((void*)(uintptr_t)osfhandle, access != 0);
  if (fd < 0) {
    set_errno_from_host(errno);
    return -1;
  }
#ifdef _WIN32
  const bool configured = ::_setmode(fd, (flags & _O_TEXT) ? _O_TEXT : _O_BINARY) >= 0;
#else
  const int current = fcntl(fd, F_GETFL);
  constexpr int k_windows_append = 0x0008;
  const bool configured = current >= 0 &&
      (!(flags & k_windows_append) || fcntl(fd, F_SETFL, current | O_APPEND) == 0);
#endif
  if (!configured) {
    const int error = errno;
    close_host_fd(fd);
    set_errno_from_host(error);
    return -1;
  }
  const int slot = alloc_file_slot(nullptr, fd);
  if (slot < 0) {
    close_host_fd(fd);
    set_errno_from_host(EMFILE);
    return -1;
  }
  return slot;
}

#ifdef _WIN32
using pfn_open_osf = i32 (TRT_GUEST_ABI*)(i64, i32);

// The console can raise STATUS_INVALID_HANDLE instead of returning an error
// from the native GetFileType path. Leave unrelated faults to the usual handler.
__declspec(noinline) static i32 open_native_osfhandle(pfn_open_osf open, i64 handle,
                                                      i32 flags) {
  __try {
    return open(handle, flags);
  } __except (GetExceptionCode() == 0xC0000008u ? EXCEPTION_EXECUTE_HANDLER
                                             : EXCEPTION_CONTINUE_SEARCH) {
    ::_set_errno(EBADF);
    return -1;
  }
}
#endif

// Guard real OS ucrtbase!_open_osfhandle against Tiramisu synthetic handles
// (0x777... VFS handles, 0x5B... sync handles, -10..-12 stdio pseudo handles).
// Passing a synthetic handle to OS GetFileType raises 0xC0000008 under UWP
// strict-handle policy (PrismLauncher Qt6Core.dll crash).
extern "C" i32 TRT_GUEST_ABI trt_ucrt_open_osfhandle(i64 osfhandle, i32 flags) {
#ifdef _WIN32
  const u64 hv = (u64)osfhandle;
  if (osfhandle == -10 || osfhandle == -11 || osfhandle == -12) {
    const int std_fd = (int)(-osfhandle - 10);
    const int dup_fd = ::_dup(std_fd);
    if (dup_fd >= 0) return dup_fd;
    return ::_open("NUL", (std_fd == 0) ? _O_RDONLY : _O_WRONLY);
  }
  if ((hv >> 20) == 0x777ull) {
    const int mode = flags & (_O_TEXT | _O_BINARY | _O_WTEXT | _O_U16TEXT | _O_U8TEXT);
    if (mode && (mode & (mode - 1))) {
      ::_set_errno(EINVAL);
      return -1;
    }
    const int dup_fd = trt_file_dup_host_fd((void*)(uintptr_t)hv, 0);
    if (dup_fd < 0) return -1;
    if (mode && ::_setmode(dup_fd, mode) < 0) {
      const int error = errno;
      ::_close(dup_fd);
      ::_set_errno(error);
      return -1;
    }
    return dup_fd;
  }
  // Reject non-file synthetic handles before OS GetFileType can trap.
  if (hv == 0 || hv == (u64)-1 || hv == 0xFFFFFFFFu ||
      (hv & 0xFFF00000ull) == 0x5B000000ull ||
      (hv >> 20) == 0x530ull || (hv & 0xFFFF0000ull) == 0x70000000ull ||
      (hv >> 20) == 0x778ull) {
    ::_set_errno(EBADF);
    return -1;
  }
  static pfn_open_osf s_real = []() -> pfn_open_osf {
    HMODULE u = ::GetModuleHandleW(L"ucrtbase.dll");
    return u ? (pfn_open_osf)::GetProcAddress(u, "_open_osfhandle") : nullptr;
  }();
  if (s_real) return open_native_osfhandle(s_real, osfhandle, flags);
  ::_set_errno(EBADF);
  return -1;
#else
  return crt__open_osfhandle(osfhandle, flags);
#endif
}

i64 TRT_GUEST_ABI crt__get_osfhandle(i32 gfd) {
  if (gfd >= 0 && gfd <= 2) return (i64)std_pseudo_handle(gfd);
  int hfd = host_fd_of(gfd);
  if (hfd < 0) { set_errno_from_host(EBADF); return -1; }
#ifdef _WIN32
  return (i64)_get_osfhandle(hfd);
#else
  return (i64)hfd;
#endif
}
i32 TRT_GUEST_ABI crt__wchdir(const u16* dir) {
  auto fn = (pfn_SetCurrentDirW)k32_sym("SetCurrentDirectoryW");
  if (fn && dir && fn(dir)) return 0;
  set_errno_from_host(ENOENT);
  return -1;
}
i32 TRT_GUEST_ABI crt__chdir(const char* dir) {
  if (!dir) { set_errno_from_host(EINVAL); return -1; }
  u16 w[512];
  ascii_to_u16(dir, w, 512);
  return crt__wchdir(w);
}
u16* TRT_GUEST_ABI crt__wgetcwd(u16* buf, i32 maxlen) {
  auto fn = (pfn_GetCurrentDirW)k32_sym("GetCurrentDirectoryW");
  if (!fn) return nullptr;
  u16 tmp[512];
  u32 n = fn(512, tmp);
  if (!n) return nullptr;
  if (!buf) {
    u64 need = (u64)n + 1;
    u16* p = (u16*)crt_malloc(need * 2);  // charged + tracked
    if (p) memcpy(p, tmp, (size_t)need * 2);
    return p;
  }
  if ((u32)maxlen <= n) { set_errno_from_host(ERANGE); return nullptr; }
  memcpy(buf, tmp, ((size_t)n + 1) * 2);
  return buf;
}
char* TRT_GUEST_ABI crt__getcwd(char* buf, i32 maxlen) {
  auto fn = (pfn_GetCurrentDirW)k32_sym("GetCurrentDirectoryW");
  if (!fn) return nullptr;
  u16 wtmp[512];
  u32 n = fn(512, wtmp);
  if (!n) return nullptr;
  char tmp[512];
  u16_to_ascii(wtmp, tmp, sizeof(tmp));
  u32 len = (u32)strlen(tmp);
  if (!buf) {
    char* p = (char*)crt_malloc((u64)len + 1);  // charged + tracked
    if (p) memcpy(p, tmp, (size_t)len + 1);
    return p;
  }
  if (maxlen <= (i32)len) { set_errno_from_host(ERANGE); return nullptr; }
  memcpy(buf, tmp, (size_t)len + 1);
  return buf;
}

typedef u32  (TRT_GUEST_ABI* pfn_GetEnvW)(const u16*, u16*, u32);
typedef i32  (TRT_GUEST_ABI* pfn_SetEnvW)(const u16*, const u16*);
typedef void* (TRT_GUEST_ABI* pfn_FindFirstW)(const u16*, void*);
typedef i32  (TRT_GUEST_ABI* pfn_FindNextW)(void*, void*);
typedef i32  (TRT_GUEST_ABI* pfn_FindClose)(void*);

u16 g_wgetenv_ring[16][1024] = {};
u32 g_wgetenv_idx = 0;

u16* TRT_GUEST_ABI crt__wgetenv(const u16* name) {
  if (!name || !name[0]) { set_errno_from_host(EINVAL); return nullptr; }
  auto fn = (pfn_GetEnvW)k32_sym("GetEnvironmentVariableW");
  if (!fn) return nullptr;
  u16 tmp[1024];
  u32 n = fn(name, tmp, 1024);
  if (n == 0 || n >= 1024) return nullptr;
  crt_lock(7);
  u16* slot = g_wgetenv_ring[g_wgetenv_idx++ & 15u];
  memcpy(slot, tmp, ((size_t)n + 1) * 2);
  crt_unlock(7);
  return slot;
}
i32 TRT_GUEST_ABI crt__wputenv_s(const u16* name, const u16* value) {
  if (!name || !name[0] || !value) { set_errno_from_host(EINVAL); return EINVAL; }
  auto fn = (pfn_SetEnvW)k32_sym("SetEnvironmentVariableW");
  if (!fn) { set_errno_from_host(EINVAL); return EINVAL; }
  return fn(name, value[0] ? value : nullptr) ? 0 : EINVAL;
}
i32 TRT_GUEST_ABI crt__wputenv(const u16* envstr) {
  if (!envstr) { set_errno_from_host(EINVAL); return -1; }
  const u16* eq = envstr;
  while (*eq && *eq != (u16)'=') ++eq;
  if (*eq != (u16)'=' || eq == envstr) { set_errno_from_host(EINVAL); return -1; }
  size_t klen = (size_t)(eq - envstr);
  if (klen >= 256) { set_errno_from_host(EINVAL); return -1; }
  u16 key[256];
  memcpy(key, envstr, klen * 2);
  key[klen] = 0;
  const u16* val = eq + 1;
  return crt__wputenv_s(key, val) == 0 ? 0 : -1;
}

static i64 ft_bytes_to_time64(const u8* ft) {
  u64 lo = *(const u32*)(ft + 0);
  u64 hi = *(const u32*)(ft + 4);
  u64 v = (hi << 32) | lo;
  if (v < 116444736000000000ULL) return 0;
  return (i64)((v - 116444736000000000ULL) / 10000000ULL);
}

enum find_kind {
  FK_64 = 0, FK_W64 = 1, FK_64I32 = 2, FK_W64I32 = 3,
  FK_32 = 4, FK_W32 = 5, FK_32I64 = 6, FK_W32I64 = 7,
};

static void fill_msvcrt_find_data(int kind, const u8* wfd, void* dst) {
  const u32 attrib = (*(const u32*)(wfd + 0)) & 0x37u;
  const i64 tc = ft_bytes_to_time64(wfd + 4);
  const i64 ta = ft_bytes_to_time64(wfd + 12);
  const i64 tw = ft_bytes_to_time64(wfd + 20);
  const u64 sz = ((u64)*(const u32*)(wfd + 28) << 32) | *(const u32*)(wfd + 32);
  const u16* wname = (const u16*)(wfd + 44);
  u8* d = (u8*)dst;
  switch (kind) {
    case FK_64:
      memset(d, 0, 304);
      *(u32*)(d + 0) = attrib; *(i64*)(d + 8) = tc; *(i64*)(d + 16) = ta;
      *(i64*)(d + 24) = tw; *(i64*)(d + 32) = (i64)sz;
      u16_to_ascii(wname, (char*)(d + 40), 260);
      break;
    case FK_W64:
      memset(d, 0, 560);
      *(u32*)(d + 0) = attrib; *(i64*)(d + 8) = tc; *(i64*)(d + 16) = ta;
      *(i64*)(d + 24) = tw; *(i64*)(d + 32) = (i64)sz;
      for (size_t i = 0; i < 259 && wname[i]; ++i) ((u16*)(d + 40))[i] = wname[i];
      break;
    case FK_64I32:
      memset(d, 0, 296);
      *(u32*)(d + 0) = attrib; *(i64*)(d + 8) = tc; *(i64*)(d + 16) = ta;
      *(i64*)(d + 24) = tw; *(u32*)(d + 32) = (u32)sz;
      u16_to_ascii(wname, (char*)(d + 36), 260);
      break;
    case FK_W64I32:
      memset(d, 0, 560);
      *(u32*)(d + 0) = attrib; *(i64*)(d + 8) = tc; *(i64*)(d + 16) = ta;
      *(i64*)(d + 24) = tw; *(u32*)(d + 32) = (u32)sz;
      for (size_t i = 0; i < 259 && wname[i]; ++i) ((u16*)(d + 36))[i] = wname[i];
      break;
    case FK_32:
      memset(d, 0, 280);
      *(u32*)(d + 0) = attrib; *(i32*)(d + 4) = (i32)tc; *(i32*)(d + 8) = (i32)ta;
      *(i32*)(d + 12) = (i32)tw; *(u32*)(d + 16) = (u32)sz;
      u16_to_ascii(wname, (char*)(d + 20), 260);
      break;
    case FK_W32:
      memset(d, 0, 540);
      *(u32*)(d + 0) = attrib; *(i32*)(d + 4) = (i32)tc; *(i32*)(d + 8) = (i32)ta;
      *(i32*)(d + 12) = (i32)tw; *(u32*)(d + 16) = (u32)sz;
      for (size_t i = 0; i < 259 && wname[i]; ++i) ((u16*)(d + 20))[i] = wname[i];
      break;
    case FK_32I64:
      memset(d, 0, 288);
      *(u32*)(d + 0) = attrib; *(i32*)(d + 4) = (i32)tc; *(i32*)(d + 8) = (i32)ta;
      *(i32*)(d + 12) = (i32)tw; *(i64*)(d + 16) = (i64)sz;
      u16_to_ascii(wname, (char*)(d + 24), 260);
      break;
    case FK_W32I64:
      memset(d, 0, 544);
      *(u32*)(d + 0) = attrib; *(i32*)(d + 4) = (i32)tc; *(i32*)(d + 8) = (i32)ta;
      *(i32*)(d + 12) = (i32)tw; *(i64*)(d + 16) = (i64)sz;
      for (size_t i = 0; i < 259 && wname[i]; ++i) ((u16*)(d + 24))[i] = wname[i];
      break;
  }
}

static i64 msvcrt_findfirst_impl(const char* pat8, const u16* pat16, void* data, int kind) {
  if ((!pat8 && !pat16) || !data) { set_errno_from_host(EINVAL); return -1; }
  auto fn = (pfn_FindFirstW)k32_sym("FindFirstFileW");
  if (!fn) { set_errno_from_host(ENOENT); return -1; }
  u16 wbuf[512];
  const u16* wp = pat16;
  if (!wp) { ascii_to_u16(pat8, wbuf, 512); wp = wbuf; }
  u8 wfd[592];
  void* h = fn(wp, wfd);
  if (h == (void*)(uintptr_t)-1) { set_errno_from_host(ENOENT); return -1; }
  fill_msvcrt_find_data(kind, wfd, data);
  return (i64)(intptr_t)h;
}

static i32 msvcrt_findnext_impl(i64 handle, void* data, int kind) {
  if (handle == -1 || !data) { set_errno_from_host(EINVAL); return -1; }
  auto fn = (pfn_FindNextW)k32_sym("FindNextFileW");
  if (!fn) { set_errno_from_host(ENOENT); return -1; }
  u8 wfd[592];
  if (!fn((void*)(intptr_t)handle, wfd)) { set_errno_from_host(ENOENT); return -1; }
  fill_msvcrt_find_data(kind, wfd, data);
  return 0;
}

i64 TRT_GUEST_ABI crt__findfirst64(const char* p, void* d) { return msvcrt_findfirst_impl(p, nullptr, d, FK_64); }
i64 TRT_GUEST_ABI crt__wfindfirst64(const u16* p, void* d) { return msvcrt_findfirst_impl(nullptr, p, d, FK_W64); }
i64 TRT_GUEST_ABI crt__findfirst64i32(const char* p, void* d) { return msvcrt_findfirst_impl(p, nullptr, d, FK_64I32); }
i64 TRT_GUEST_ABI crt__wfindfirst64i32(const u16* p, void* d) { return msvcrt_findfirst_impl(nullptr, p, d, FK_W64I32); }
i64 TRT_GUEST_ABI crt__findfirst32(const char* p, void* d) { return msvcrt_findfirst_impl(p, nullptr, d, FK_32); }
i64 TRT_GUEST_ABI crt__wfindfirst32(const u16* p, void* d) { return msvcrt_findfirst_impl(nullptr, p, d, FK_W32); }
i64 TRT_GUEST_ABI crt__findfirst32i64(const char* p, void* d) { return msvcrt_findfirst_impl(p, nullptr, d, FK_32I64); }
i64 TRT_GUEST_ABI crt__wfindfirst32i64(const u16* p, void* d) { return msvcrt_findfirst_impl(nullptr, p, d, FK_W32I64); }

i32 TRT_GUEST_ABI crt__findnext64(i64 h, void* d) { return msvcrt_findnext_impl(h, d, FK_64); }
i32 TRT_GUEST_ABI crt__wfindnext64(i64 h, void* d) { return msvcrt_findnext_impl(h, d, FK_W64); }
i32 TRT_GUEST_ABI crt__findnext64i32(i64 h, void* d) { return msvcrt_findnext_impl(h, d, FK_64I32); }
i32 TRT_GUEST_ABI crt__wfindnext64i32(i64 h, void* d) { return msvcrt_findnext_impl(h, d, FK_W64I32); }
i32 TRT_GUEST_ABI crt__findnext32(i64 h, void* d) { return msvcrt_findnext_impl(h, d, FK_32); }
i32 TRT_GUEST_ABI crt__wfindnext32(i64 h, void* d) { return msvcrt_findnext_impl(h, d, FK_W32); }
i32 TRT_GUEST_ABI crt__findnext32i64(i64 h, void* d) { return msvcrt_findnext_impl(h, d, FK_32I64); }
i32 TRT_GUEST_ABI crt__wfindnext32i64(i64 h, void* d) { return msvcrt_findnext_impl(h, d, FK_W32I64); }

i32 TRT_GUEST_ABI crt__findclose(i64 h) {
  if (h == -1) { set_errno_from_host(EINVAL); return -1; }
  auto fn = (pfn_FindClose)k32_sym("FindClose");
  return (fn && fn((void*)(intptr_t)h)) ? 0 : -1;
}

// Shared Wine-ported CRT core: defines every trt_crt_* function declared in
// bridge_msvcrt.h (see trt_crt_core.inc for attribution + the POSIX->UWP map).
#include "trt_crt_core.inc"

// ---------- __builtin_ms_va_list formatting (shared core in trt_crt_*) ------
struct ms_va_format_ctx {
  ms_va_list* ap;
};
u64 ms_va_fmt_next_u64(void* user, bool) {
  return ms_va_arg(*static_cast<ms_va_format_ctx*>(user)->ap, u64);
}
u64 ms_va_fmt_next_f64(void* user) {
  double d = ms_va_arg(*static_cast<ms_va_format_ctx*>(user)->ap, double);
  u64 bits = 0;
  memcpy(&bits, &d, sizeof(bits));
  return bits;
}
struct u64_va_format_ctx {
  const u64* va;
  size_t ai;
};
u64 u64_fmt_next_u64(void* user, bool) {
  auto* c = static_cast<u64_va_format_ctx*>(user);
  return c->va ? c->va[c->ai++] : 0;
}
u64 u64_fmt_next_f64(void* user) {
  return u64_fmt_next_u64(user, true);
}
const char* host_identity_cstr(void*, u64 ptrv) {
  return reinterpret_cast<const char*>(static_cast<uintptr_t>(ptrv));
}
const u16* host_identity_wstr(void*, u64 ptrv) {
  return reinterpret_cast<const u16*>(static_cast<uintptr_t>(ptrv));
}

int format_ms_vsnprintf(char* out, size_t cap, const char* fmt, ms_va_list* ap) {
  ms_va_format_ctx ctx{ap};
  const trt_crt_va_reader rd{
      &ctx, true, &ms_va_fmt_next_u64, &ms_va_fmt_next_f64,
      &host_identity_cstr, &host_identity_wstr};
  return trt_crt_format_va(out, cap, fmt, true, &rd);
}

// Careful! On Win64 (and Clang __builtin_ms_va_list), va_list passed to
// vsnprintf/vfprintf IS literally `char*` pointing to stacked 64-bit arg slots!
// Reading slots as *(u64*)cur / *(double*)cur matches Win64 va_list 100%!
int format_ms_va_ptr(char* out, size_t cap, const char* fmt, const u64* va,
                     bool terminate = true) {
  u64_va_format_ctx ctx{va, 0};
  const trt_crt_va_reader rd{
      &ctx, true, &u64_fmt_next_u64, &u64_fmt_next_f64,
      &host_identity_cstr, &host_identity_wstr};
  return trt_crt_format_va(out, cap, fmt, terminate, &rd);
}

i32 TRT_GUEST_ABI crt__vsnprintf_real(char* buf, u64 cnt, const char* fmt, const u64* va) {
  int n = format_ms_va_ptr(buf, (size_t)cnt, fmt, va);
  return (buf && (size_t)n >= (size_t)cnt) ? -1 : n;
}

// The VC10 spelling predates C99 snprintf. Exact fit has no terminator and
// returns count. Truncation writes count bytes and returns -1.
static i32 TRT_GUEST_ABI crt_vc10_vsnprintf(char* buf, u64 count, const char* fmt, const u64* va) {
  if (!buf || !fmt) return -1;
  const i32 n = format_ms_va_ptr(buf, (size_t)count, fmt, va, false);
  return n < 0 || (u64)n > count ? -1 : n;
}

i32 TRT_GUEST_ABI crt__vsnprintf_s(char* buf, u64 sz, u64 maxcnt,
                                   const char* fmt, const u64* va) {
  u64_va_format_ctx ctx{va, 0};
  const trt_crt_va_reader reader{
      &ctx, true, &u64_fmt_next_u64, &u64_fmt_next_f64,
      &host_identity_cstr, &host_identity_wstr};
  i32 error = 0;
  const i32 written = trt_crt_format_secure(buf, sz, maxcnt, fmt, &reader, &error);
  if (error) set_errno_from_host(error);
  return written;
}

i32 TRT_GUEST_ABI crt__vscprintf(const char* fmt, const u64* va) {
  return format_ms_va_ptr(nullptr, 0, fmt, va);
}

i32 TRT_GUEST_ABI crt_vfprintf(void* gf, const char* fmt, const u64* va) {
  char buf[1024];
  int n = format_ms_va_ptr(buf, sizeof(buf), fmt, va);
  if (n < 0) return n;
  if (n < (int)sizeof(buf)) {
    crt_fwrite(buf, 1, (u64)n, gf);
  } else {
    std::unique_ptr<char[]> big(new (std::nothrow) char[(size_t)n + 1]);
    if (!big) return -1;
    format_ms_va_ptr(big.get(), (size_t)n + 1, fmt, va);
    crt_fwrite(big.get(), 1, (u64)n, gf);
  }
  return n;
}

i32 TRT_GUEST_ABI crt_fprintf(void* gf, const char* fmt, ...) {
  char buf[1024];
  ms_va_list ap;
  ms_va_start(ap, fmt);
  int n = format_ms_vsnprintf(buf, sizeof(buf), fmt, &ap);
  ms_va_end(ap);
  if (n < 0) return n;
  if (n < (int)sizeof(buf)) {
    crt_fwrite(buf, 1, (u64)n, gf);
  } else {
    std::unique_ptr<char[]> big(new (std::nothrow) char[(size_t)n + 1]);
    if (!big) return -1;
    ms_va_list ap2;
    ms_va_start(ap2, fmt);
    format_ms_vsnprintf(big.get(), (size_t)n + 1, fmt, &ap2);
    ms_va_end(ap2);
    crt_fwrite(big.get(), 1, (u64)n, gf);
  }
  return n;
}

// ---------- wide formatters + sprintf / sscanf ----------------------------
template <typename NextU64>
int format_ms_ws_impl(u16* out, size_t cap, const u16* wfmt, NextU64 next_u64) {
  size_t pos = 0;
  auto putc_w = [&](u16 c) {
    if (out && pos + 1 < cap) out[pos] = c;
    ++pos;
  };
  auto puts_w = [&](const u16* s, size_t n) {
    for (size_t i = 0; i < n; ++i) putc_w(s[i]);
  };
  auto puts_a = [&](const char* s, size_t n) {
    for (size_t i = 0; i < n; ++i) putc_w((u16)(u8)s[i]);
  };
  for (const u16* p = wfmt; p && *p; ++p) {
    if (*p != '%') { putc_w(*p); continue; }
    ++p;
    if (*p == '%') { putc_w('%'); continue; }
    char spec[32];
    size_t si = 0;
    spec[si++] = '%';
    bool zero = false, left = false;
    while ((*p == '-' || *p == '+' || *p == ' ' || *p == '#' || *p == '0') &&
           si + 1 < sizeof(spec)) {
      if (*p == '0') zero = true;
      if (*p == '-') left = true;
      spec[si++] = (char)*p++;
    }
    int width = -1, prec = -1;
    if (*p == '*') {
      width = (int)(i32)next_u64();
      ++p;
      if (si + 12 < sizeof(spec)) si += (size_t)snprintf(spec + si, sizeof(spec) - si, "%d", width);
    } else {
      while (*p >= '0' && *p <= '9' && si + 1 < sizeof(spec)) {
        if (width < 0) width = 0;
        width = width * 10 + (*p - '0');
        spec[si++] = (char)*p++;
      }
    }
    if (*p == '.') {
      if (si + 1 < sizeof(spec)) spec[si++] = '.';
      ++p;
      if (*p == '*') {
        prec = (int)(i32)next_u64();
        ++p;
        if (si + 12 < sizeof(spec)) si += (size_t)snprintf(spec + si, sizeof(spec) - si, "%d", prec);
      } else {
        prec = 0;
        while (*p >= '0' && *p <= '9' && si + 1 < sizeof(spec)) {
          prec = prec * 10 + (*p - '0');
          spec[si++] = (char)*p++;
        }
      }
    }
    int len_mod = 0;
    if (p[0] == 'I' && p[1] == '6' && p[2] == '4') { len_mod = 2; p += 3; }
    else if (p[0] == 'I' && p[1] == '3' && p[2] == '2') { len_mod = 0; p += 3; }
    else if (p[0] == 'l' && p[1] == 'l') { len_mod = 2; p += 2; }
    else if (*p == 'l') { len_mod = 1; ++p; }
    else if (*p == 'h') { len_mod = 4; ++p; if (*p == 'h') ++p; }
    else if (*p == 'z' || *p == 't' || *p == 'j' || *p == 'I') { len_mod = 2; ++p; }
    const u16 conv16 = *p;
    if (!conv16) break;
    const char conv = (conv16 < 0x80) ? (char)conv16 : '?';
    if (conv == 's' || conv == 'S') {
      const u64 ptrv = next_u64();
      const bool narrow = (conv == 'S') || (len_mod == 4);
      if (!narrow) {
        static const u16 wnull[] = {'(','n','u','l','l',')',0};
        const u16* ws = (const u16*)(uintptr_t)ptrv;
        if (!ws) ws = wnull;
        size_t l = 0;
        while (ws[l]) ++l;
        if (prec >= 0 && (size_t)prec < l) l = (size_t)prec;
        if (!left && width > (int)l) for (int k = 0; k < width - (int)l; ++k) putc_w(zero ? '0' : ' ');
        puts_w(ws, l);
        if (left && width > (int)l) for (int k = 0; k < width - (int)l; ++k) putc_w(' ');
      } else {
        const char* s = (const char*)(uintptr_t)ptrv;
        if (!s) s = "(null)";
        size_t l = strlen(s);
        if (prec >= 0 && (size_t)prec < l) l = (size_t)prec;
        if (!left && width > (int)l) for (int k = 0; k < width - (int)l; ++k) putc_w(zero ? '0' : ' ');
        puts_a(s, l);
        if (left && width > (int)l) for (int k = 0; k < width - (int)l; ++k) putc_w(' ');
      }
      continue;
    }
    if (conv == 'c' || conv == 'C') {
      putc_w((u16)next_u64());
      continue;
    }
    char tmp[128];
    if (conv == 'f' || conv == 'F' || conv == 'e' || conv == 'E' ||
        conv == 'g' || conv == 'G') {
      const u64 bits = next_u64();
      double d = 0.0;
      memcpy(&d, &bits, 8);
      spec[si] = conv; spec[si + 1] = 0;
      int n = snprintf(tmp, sizeof(tmp), spec, d);
      if (n > 0) puts_a(tmp, (size_t)n < sizeof(tmp) ? (size_t)n : sizeof(tmp) - 1);
    } else if (conv == 'p') {
      void* vp = (void*)(uintptr_t)next_u64();
      int n = snprintf(tmp, sizeof(tmp), "%p", vp);
      if (n > 0) puts_a(tmp, (size_t)n);
    } else if (conv == 'd' || conv == 'i') {
      u64 raw = next_u64();
      i64 v = (len_mod == 2) ? (i64)raw : (i64)(i32)raw;
      if (si + 3 < sizeof(spec)) { spec[si++] = 'l'; spec[si++] = 'l'; spec[si++] = conv; spec[si] = 0; }
      int n = snprintf(tmp, sizeof(tmp), spec, (long long)v);
      if (n > 0) puts_a(tmp, (size_t)n);
    } else if (conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o') {
      u64 raw = next_u64();
      u64 v = (len_mod == 2) ? raw : (u64)(u32)raw;
      if (si + 3 < sizeof(spec)) { spec[si++] = 'l'; spec[si++] = 'l'; spec[si++] = conv; spec[si] = 0; }
      int n = snprintf(tmp, sizeof(tmp), spec, (unsigned long long)v);
      if (n > 0) puts_a(tmp, (size_t)n);
    } else {
      putc_w(conv16);
    }
  }
  if (out && cap > 0) out[(pos < cap) ? pos : (cap - 1)] = 0;
  return (int)pos;
}

i32 TRT_GUEST_ABI crt_vsnprintf_alias(char* buf, u64 cnt, const char* fmt, const u64* va) {
  return format_ms_va_ptr(buf, (size_t)cnt, fmt, va);
}
i32 TRT_GUEST_ABI crt_snprintf(char* buf, u64 cnt, const char* fmt, ...) {
  ms_va_list ap;
  ms_va_start(ap, fmt);
  int n = format_ms_vsnprintf(buf, (size_t)cnt, fmt, &ap);
  ms_va_end(ap);
  return n;
}
i32 TRT_GUEST_ABI crt__snprintf(char* buf, u64 cnt, const char* fmt, ...) {
  ms_va_list ap;
  ms_va_start(ap, fmt);
  int n = format_ms_vsnprintf(buf, (size_t)cnt, fmt, &ap);
  ms_va_end(ap);
  return (buf && (size_t)n >= (size_t)cnt) ? -1 : n;
}
i32 TRT_GUEST_ABI crt__snprintf_s(char* buf, u64 sz, u64 maxcnt, const char* fmt, ...) {
  if (!buf || sz == 0 || !fmt) return -1;
  size_t lim = (maxcnt == ~(u64)0 || maxcnt + 1 > sz) ? (size_t)sz : (size_t)maxcnt + 1;
  ms_va_list ap;
  ms_va_start(ap, fmt);
  int n = format_ms_vsnprintf(buf, lim, fmt, &ap);
  ms_va_end(ap);
  return (n < 0 || ((size_t)n >= lim && maxcnt != ~(u64)0)) ? -1 : n;
}
i32 TRT_GUEST_ABI crt_vsprintf(char* buf, const char* fmt, const u64* va) {
  return format_ms_va_ptr(buf, buf ? 65536u : 0u, fmt, va);
}
i32 TRT_GUEST_ABI crt_vsprintf_s(char* buf, u64 sz, const char* fmt, const u64* va) {
  if (!buf || sz == 0 || !fmt) return -1;
  return format_ms_va_ptr(buf, (size_t)sz, fmt, va);
}
i32 TRT_GUEST_ABI crt_sprintf(char* buf, const char* fmt, ...) {
  ms_va_list ap;
  ms_va_start(ap, fmt);
  int n = format_ms_vsnprintf(buf, buf ? 65536u : 0u, fmt, &ap);
  ms_va_end(ap);
  return n;
}
i32 TRT_GUEST_ABI crt_sprintf_s(char* buf, u64 sz, const char* fmt, ...) {
  if (!buf || sz == 0 || !fmt) return -1;
  ms_va_list ap;
  ms_va_start(ap, fmt);
  int n = format_ms_vsnprintf(buf, (size_t)sz, fmt, &ap);
  ms_va_end(ap);
  return n;
}
i32 TRT_GUEST_ABI crt__vsnwprintf(u16* buf, u64 cnt, const u16* fmt, const u64* va) {
  size_t ai = 0;
  int n = format_ms_ws_impl(buf, (size_t)cnt, fmt, [&]() -> u64 { return va ? va[ai++] : 0; });
  return (buf && (size_t)n >= (size_t)cnt) ? -1 : n;
}
i32 TRT_GUEST_ABI crt__vsnwprintf_s(u16* buf, u64 sz, u64 maxcnt, const u16* fmt, const u64* va) {
  if (!buf || sz == 0 || !fmt) return -1;
  size_t lim = (maxcnt == ~(u64)0 || maxcnt + 1 > sz) ? (size_t)sz : (size_t)maxcnt + 1;
  size_t ai = 0;
  int n = format_ms_ws_impl(buf, lim, fmt, [&]() -> u64 { return va ? va[ai++] : 0; });
  return (n < 0 || ((size_t)n >= lim && maxcnt != ~(u64)0)) ? -1 : n;
}
i32 TRT_GUEST_ABI crt_vswprintf(u16* buf, u64 cnt, const u16* fmt, const u64* va) {
  size_t ai = 0;
  return format_ms_ws_impl(buf, (size_t)cnt, fmt, [&]() -> u64 { return va ? va[ai++] : 0; });
}
i32 TRT_GUEST_ABI crt__vscwprintf(const u16* fmt, const u64* va) {
  size_t ai = 0;
  return format_ms_ws_impl(nullptr, 0, fmt, [&]() -> u64 { return va ? va[ai++] : 0; });
}
i32 TRT_GUEST_ABI crt__snwprintf(u16* buf, u64 cnt, const u16* fmt, ...) {
  ms_va_list ap;
  ms_va_start(ap, fmt);
  int n = format_ms_ws_impl(buf, (size_t)cnt, fmt, [&]() -> u64 { return ms_va_arg(ap, u64); });
  ms_va_end(ap);
  return (buf && (size_t)n >= (size_t)cnt) ? -1 : n;
}
i32 TRT_GUEST_ABI crt__snwprintf_s(u16* buf, u64 sz, u64 maxcnt, const u16* fmt, ...) {
  if (!buf || sz == 0 || !fmt) return -1;
  size_t lim = (maxcnt == ~(u64)0 || maxcnt + 1 > sz) ? (size_t)sz : (size_t)maxcnt + 1;
  ms_va_list ap;
  ms_va_start(ap, fmt);
  int n = format_ms_ws_impl(buf, lim, fmt, [&]() -> u64 { return ms_va_arg(ap, u64); });
  ms_va_end(ap);
  return (n < 0 || ((size_t)n >= lim && maxcnt != ~(u64)0)) ? -1 : n;
}
i32 TRT_GUEST_ABI crt_swprintf(u16* buf, u64 cnt, const u16* fmt, ...) {
  ms_va_list ap;
  ms_va_start(ap, fmt);
  int n = format_ms_ws_impl(buf, (size_t)cnt, fmt, [&]() -> u64 { return ms_va_arg(ap, u64); });
  ms_va_end(ap);
  return n;
}
i32 TRT_GUEST_ABI crt_swprintf_s(u16* buf, u64 sz, const u16* fmt, ...) {
  if (!buf || sz == 0 || !fmt) return -1;
  ms_va_list ap;
  ms_va_start(ap, fmt);
  int n = format_ms_ws_impl(buf, (size_t)sz, fmt, [&]() -> u64 { return ms_va_arg(ap, u64); });
  ms_va_end(ap);
  return n;
}

void* ms_va_scan_next_out(void* user, size_t /*min_bytes*/, u64* cap_out, bool need_cap) {
  auto* ctx = static_cast<ms_va_format_ctx*>(user);
  void* ptr = ms_va_arg(*ctx->ap, void*);
  if (need_cap && cap_out) *cap_out = ms_va_arg(*ctx->ap, u64);
  return ptr;
}

i32 TRT_GUEST_ABI crt_sscanf(const char* str, const char* fmt, ...) {
  ms_va_list ap;
  ms_va_start(ap, fmt);
  ms_va_format_ctx ctx{&ap};
  const trt_crt_scan_reader rd{&ctx, &ms_va_scan_next_out};
  int r = trt_crt_sscanf_va(str, fmt, false, &rd);
  ms_va_end(ap);
  return r;
}
i32 TRT_GUEST_ABI crt_sscanf_s(const char* str, const char* fmt, ...) {
  ms_va_list ap;
  ms_va_start(ap, fmt);
  ms_va_format_ctx ctx{&ap};
  const trt_crt_scan_reader rd{&ctx, &ms_va_scan_next_out};
  int r = trt_crt_sscanf_va(str, fmt, true, &rd);
  ms_va_end(ap);
  return r;
}

// ---------- Additional C math / string / wide / VFS filesystem APIs -------
double TRT_GUEST_ABI crt_sin(double x) { return sin(x); }
double TRT_GUEST_ABI crt_cos(double x) { return cos(x); }
double TRT_GUEST_ABI crt_sqrt(double x) { return sqrt(x); }
double TRT_GUEST_ABI crt_pow(double x, double y) { return pow(x, y); }
double TRT_GUEST_ABI crt_floor(double x) { return floor(x); }
double TRT_GUEST_ABI crt_fmod(double x, double y) { return fmod(x, y); }
double TRT_GUEST_ABI crt_atan2(double y, double x) { return atan2(y, x); }
double TRT_GUEST_ABI crt_fabs(double x) { return fabs(x); }
double TRT_GUEST_ABI crt_exp(double x) { return exp(x); }
double TRT_GUEST_ABI crt_log(double x) { return log(x); }
double TRT_GUEST_ABI crt_log2(double x) { return log2(x); }
double TRT_GUEST_ABI crt_trunc(double x) { return trunc(x); }
double TRT_GUEST_ABI crt_round(double x) { return round(x); }
double TRT_GUEST_ABI crt_ldexp(double x, i32 e) { return ldexp(x, e); }
double TRT_GUEST_ABI crt_frexp(double x, i32* e) { int ee = 0; double r = frexp(x, &ee); if (e) *e = ee; return r; }
double TRT_GUEST_ABI crt_modf(double x, double* iptr) { return modf(x, iptr); }
float  TRT_GUEST_ABI crt_sinf(float x) { return sinf(x); }
float  TRT_GUEST_ABI crt_cosf(float x) { return cosf(x); }
float  TRT_GUEST_ABI crt_sqrtf(float x) { return sqrtf(x); }
float  TRT_GUEST_ABI crt_powf(float x, float y) { return powf(x, y); }
float  TRT_GUEST_ABI crt_floorf(float x) { return floorf(x); }
float  TRT_GUEST_ABI crt_fmodf(float x, float y) { return fmodf(x, y); }
float  TRT_GUEST_ABI crt_atan2f(float y, float x) { return atan2f(y, x); }
float  TRT_GUEST_ABI crt_fabsf(float x) { return fabsf(x); }
float  TRT_GUEST_ABI crt_expf(float x) { return expf(x); }
float  TRT_GUEST_ABI crt_logf(float x) { return logf(x); }
i32    TRT_GUEST_ABI crt__isnan(double x) { return isnan(x) ? 1 : 0; }
i32    TRT_GUEST_ABI crt__finite(double x) { return isfinite(x) ? 1 : 0; }
double TRT_GUEST_ABI crt__copysign(double x, double y) { return copysign(x, y); }

u16* TRT_GUEST_ABI crt_wcscat(u16* d, const u16* s) {
  u16* p = d + crt_wcslen(d);
  while ((*p++ = *s++) != 0) {}
  return d;
}
u16* TRT_GUEST_ABI crt_wcsncat(u16* d, const u16* s, u64 n) {
  u16* p = d + crt_wcslen(d);
  u64 i = 0;
  for (; i < n && s[i]; ++i) p[i] = s[i];
  p[i] = 0;
  return d;
}
u16* TRT_GUEST_ABI crt_wcsncpy(u16* d, const u16* s, u64 n) {
  u64 i = 0;
  for (; i < n && s[i]; ++i) d[i] = s[i];
  for (; i < n; ++i) d[i] = 0;
  return d;
}
i32 TRT_GUEST_ABI crt_wcsncmp(const u16* a, const u16* b, u64 n) {
  for (u64 i = 0; i < n; ++i) {
    if (a[i] != b[i] || a[i] == 0) return (i32)a[i] - (i32)b[i];
  }
  return 0;
}
u16* TRT_GUEST_ABI crt_wcschr(const u16* s, u16 c) {
  for (; *s; ++s) if (*s == c) return (u16*)s;
  return (c == 0) ? (u16*)s : nullptr;
}
u16* TRT_GUEST_ABI crt_wcsrchr(const u16* s, u16 c) {
  const u16* last = nullptr;
  for (; *s; ++s) if (*s == c) last = s;
  return (c == 0) ? (u16*)s : (u16*)last;
}
u16* TRT_GUEST_ABI crt_wcsstr(const u16* h, const u16* n) {
  if (!*n) return (u16*)h;
  const u64 nlen = crt_wcslen(n);
  for (; *h; ++h) if (crt_wcsncmp(h, n, nlen) == 0) return (u16*)h;
  return nullptr;
}
i32 TRT_GUEST_ABI crt__wcsicmp(const u16* a, const u16* b) {
  while (*a && *b) {
    int d = (int)crt_towlower(*a) - (int)crt_towlower(*b);
    if (d) return d;
    ++a; ++b;
  }
  return (int)crt_towlower(*a) - (int)crt_towlower(*b);
}
i32 TRT_GUEST_ABI crt__wcsnicmp(const u16* a, const u16* b, u64 n) {
  for (u64 i = 0; i < n; ++i) {
    int d = (int)crt_towlower(a[i]) - (int)crt_towlower(b[i]);
    if (d || a[i] == 0) return d;
  }
  return 0;
}
i32 TRT_GUEST_ABI crt__strnicmp(const char* a, const char* b, u64 n) {
  for (u64 i = 0; i < n; ++i) {
    int d = tolower((u8)a[i]) - tolower((u8)b[i]);
    if (d || a[i] == 0) return d;
  }
  return 0;
}
char* TRT_GUEST_ABI crt__strlwr(char* s) {
  for (char* p = s; p && *p; ++p) *p = (char)tolower((u8)*p);
  return s;
}
u16* TRT_GUEST_ABI crt__wcslwr(u16* s) {
  for (u16* p = s; p && *p; ++p) *p = crt_towlower(*p);
  return s;
}
u16* TRT_GUEST_ABI crt__wcsdup(const u16* s) {
  if (!s) return nullptr;
  const size_t bytes = (size_t)(crt_wcslen(s) + 1) * 2u;
  u16* p = (u16*)crt_malloc((u64)bytes);  // charged + tracked
  if (p) memcpy(p, s, bytes);
  return p;
}
u64 TRT_GUEST_ABI crt_wcstoul(const u16* s, u16** end, i32 base) {
  char buf[128];
  u16_to_ascii(s, buf, sizeof(buf));
  char* e8 = nullptr;
  unsigned long v = strtoul(buf, &e8, base);
  if (end) *end = (u16*)(s + (e8 ? (size_t)(e8 - buf) : 0));
  return (u64)v;
}
i64 TRT_GUEST_ABI crt__wcstoi64(const u16* s, u16** end, i32 base) {
  char buf[128];
  u16_to_ascii(s, buf, sizeof(buf));
  char* e8 = nullptr;
  long long v = strtoll(buf, &e8, base);
  if (end) *end = (u16*)(s + (e8 ? (size_t)(e8 - buf) : 0));
  return (i64)v;
}
u64 TRT_GUEST_ABI crt__wcstoui64(const u16* s, u16** end, i32 base) {
  char buf[128];
  u16_to_ascii(s, buf, sizeof(buf));
  char* e8 = nullptr;
  unsigned long long v = strtoull(buf, &e8, base);
  if (end) *end = (u16*)(s + (e8 ? (size_t)(e8 - buf) : 0));
  return (u64)v;
}
i32 TRT_GUEST_ABI crt_islower(i32 c)  { return islower((u8)c); }
i32 TRT_GUEST_ABI crt_isupper(i32 c)  { return isupper((u8)c); }
i32 TRT_GUEST_ABI crt_ispunct(i32 c)  { return ispunct((u8)c); }
i32 TRT_GUEST_ABI crt_iscntrl(i32 c)  { return iscntrl((u8)c); }
i32 TRT_GUEST_ABI crt_isprint(i32 c)  { return isprint((u8)c); }
i32 TRT_GUEST_ABI crt_isgraph(i32 c)  { return isgraph((u8)c); }
i32 TRT_GUEST_ABI crt_iswdigit(u16 c) { return (c < 128) ? isdigit((u8)c) : 0; }
i32 TRT_GUEST_ABI crt_iswalpha(u16 c) { return (c < 128) ? isalpha((u8)c) : 0; }
i32 TRT_GUEST_ABI crt_iswspace(u16 c) { return (c < 128) ? isspace((u8)c) : 0; }
i32 TRT_GUEST_ABI crt_iswalnum(u16 c) { return (c < 128) ? isalnum((u8)c) : 0; }
i32 TRT_GUEST_ABI crt_iswupper(u16 c) { return (c < 128) ? isupper((u8)c) : 0; }
i32 TRT_GUEST_ABI crt_iswlower(u16 c) { return (c < 128) ? islower((u8)c) : 0; }

struct win64_stat64i32 {
  u32 st_dev;
  u16 st_ino;
  u16 st_mode;
  i16 st_nlink;
  i16 st_uid;
  i16 st_gid;
  u16 _pad;
  u32 st_rdev;
  i32 st_size;
  i64 w_atime;
  i64 w_mtime;
  i64 w_ctime;
};

i32 access_path_impl(const char* p8, const u16* p16, i32 mode) {
  if (!p8 && !p16) { set_errno_from_host(EINVAL); return -1; }
  char host[1024];
  resolve_guest_path(p8, p16, (mode & 2) != 0, host, sizeof(host));
#ifdef _WIN32
  int r = _access(host, mode & 6);
#else
  int am = 0;
  if (mode == 0) am = F_OK;
  else {
    if (mode & 4) am |= R_OK;
    if (mode & 2) am |= W_OK;
  }
  int r = access(host, am);
#endif
  if (r != 0) set_errno_from_host(errno);
  return r;
}

i32 stat_path_impl(const char* p8, const u16* p16, int kind, void* out_buf) {
  if ((!p8 && !p16) || !out_buf) { set_errno_from_host(EINVAL); return -1; }
  char host[1024];
  resolve_guest_path(p8, p16, false, host, sizeof(host));
#ifdef _WIN32
  struct _stat64 st;
  if (_stat64(host, &st) != 0) { set_errno_from_host(errno); return -1; }
#else
  struct stat st;
  if (stat(host, &st) != 0) { set_errno_from_host(errno); return -1; }
#endif
  if (kind == 0) {
    win64_stat32* o = (win64_stat32*)out_buf;
    memset(o, 0, sizeof(*o));
    o->st_mode = (u16)st.st_mode;
    o->st_nlink = (i16)st.st_nlink;
    o->st_size = (i32)st.st_size;
    o->w_atime = (i32)st.st_atime;
    o->w_mtime = (i32)st.st_mtime;
    o->w_ctime = (i32)st.st_ctime;
  } else if (kind == 1) {
    win64_stat64* o = (win64_stat64*)out_buf;
    memset(o, 0, sizeof(*o));
    o->st_mode = (u16)st.st_mode;
    o->st_nlink = (i16)st.st_nlink;
    o->st_size = (i64)st.st_size;
    o->w_atime = (i64)st.st_atime;
    o->w_mtime = (i64)st.st_mtime;
    o->w_ctime = (i64)st.st_ctime;
  } else {
    win64_stat64i32* o = (win64_stat64i32*)out_buf;
    memset(o, 0, sizeof(*o));
    o->st_mode = (u16)st.st_mode;
    o->st_nlink = (i16)st.st_nlink;
    o->st_size = (i32)st.st_size;
    o->w_atime = (i64)st.st_atime;
    o->w_mtime = (i64)st.st_mtime;
    o->w_ctime = (i64)st.st_ctime;
  }
  return 0;
}

i32 TRT_GUEST_ABI crt__access(const char* p, i32 mode) { return access_path_impl(p, nullptr, mode); }
i32 TRT_GUEST_ABI crt__waccess(const u16* p, i32 mode) { return access_path_impl(nullptr, p, mode); }
i32 TRT_GUEST_ABI crt__stat(const char* p, void* st) { return stat_path_impl(p, nullptr, 0, st); }
i32 TRT_GUEST_ABI crt__stat64(const char* p, void* st) { return stat_path_impl(p, nullptr, 1, st); }
i32 TRT_GUEST_ABI crt__stat64i32(const char* p, void* st) { return stat_path_impl(p, nullptr, 2, st); }
i32 TRT_GUEST_ABI crt__wstat(const u16* p, void* st) { return stat_path_impl(nullptr, p, 0, st); }
i32 TRT_GUEST_ABI crt__wstat64(const u16* p, void* st) { return stat_path_impl(nullptr, p, 1, st); }
i32 TRT_GUEST_ABI crt__wstat64i32(const u16* p, void* st) { return stat_path_impl(nullptr, p, 2, st); }

i32 TRT_GUEST_ABI crt__unlink(const char* p) { return crt_remove(p); }
i32 TRT_GUEST_ABI crt__wunlink(const u16* p) {
  if (!p) { set_errno_from_host(EINVAL); return -1; }
  u32 werr = 0;
  if (trt_vfs_delete_file_utf16(p, &werr) == 0) return 0;
  set_errno_from_host(werr == 5 ? EACCES : ENOENT);
  return -1;
}
i32 TRT_GUEST_ABI crt__mkdir(const char* p) {
  if (!p) return -1;
  char host[1024];
  resolve_guest_path(p, nullptr, true, host, sizeof(host));
  trt_vfs_ensure_parents(host);
#ifdef _WIN32
  int r = _mkdir(host);
#else
  int r = mkdir(host, 0755);
#endif
  if (r == 0) {
    u16 w[512];
    ascii_to_u16(p, w, 512);
    trt_vfs_mark_z_deleted_utf16(w, 0, 1);
  }
  return r;
}
i32 TRT_GUEST_ABI crt__wmkdir(const u16* p) {
  if (!p) return -1;
  char host[1024];
  resolve_guest_path(nullptr, p, true, host, sizeof(host));
  trt_vfs_ensure_parents(host);
#ifdef _WIN32
  int r = _mkdir(host);
#else
  int r = mkdir(host, 0755);
#endif
  if (r == 0) trt_vfs_mark_z_deleted_utf16(p, 0, 1);
  return r;
}
i32 TRT_GUEST_ABI crt__rmdir(const char* p) {
  if (!p) { set_errno_from_host(EINVAL); return -1; }
  u16 w[512];
  ascii_to_u16(p, w, 512);
  u32 werr = 0;
  if (trt_vfs_remove_dir_utf16(w, &werr) == 0) return 0;
  set_errno_from_host(werr == 145 ? ENOTEMPTY : ENOENT);
  return -1;
}
i32 TRT_GUEST_ABI crt__wrmdir(const u16* p) {
  if (!p) { set_errno_from_host(EINVAL); return -1; }
  u32 werr = 0;
  if (trt_vfs_remove_dir_utf16(p, &werr) == 0) return 0;
  set_errno_from_host(werr == 145 ? ENOTEMPTY : ENOENT);
  return -1;
}
typedef i32 (TRT_GUEST_ABI* pfn_MoveFileExW)(const u16*, const u16*, u32);
i32 TRT_GUEST_ABI crt__wrename(const u16* oldp, const u16* newp) {
  if (!oldp || !newp) { set_errno_from_host(EINVAL); return -1; }
  auto fn = (pfn_MoveFileExW)k32_sym("MoveFileExW");
  if (fn && fn(oldp, newp, 0)) return 0;
  set_errno_from_host(ENOENT);
  return -1;
}
i32 TRT_GUEST_ABI crt_rename(const char* oldp, const char* newp) {
  if (!oldp || !newp) { set_errno_from_host(EINVAL); return -1; }
  u16 w1[512], w2[512];
  ascii_to_u16(oldp, w1, 512);
  ascii_to_u16(newp, w2, 512);
  return crt__wrename(w1, w2);
}
i32 TRT_GUEST_ABI crt__chmod(const char* p, i32 mode) {
  if (!p) return -1;
  char host[1024];
  resolve_guest_path(p, nullptr, true, host, sizeof(host));
#ifdef _WIN32
  return _chmod(host, mode);
#else
  return chmod(host, (mode_t)mode);
#endif
}
i32 TRT_GUEST_ABI crt__wchmod(const u16* p, i32 mode) {
  if (!p) return -1;
  char host[1024];
  resolve_guest_path(nullptr, p, true, host, sizeof(host));
#ifdef _WIN32
  return _chmod(host, mode);
#else
  return chmod(host, (mode_t)mode);
#endif
}

i32 TRT_GUEST_ABI crt_fwprintf(void* gf, const u16* wfmt, ...) {
  u16 wbuf[512];
  ms_va_list ap;
  ms_va_start(ap, wfmt);
  int n = format_ms_ws_impl(wbuf, sizeof(wbuf) / sizeof(wbuf[0]), wfmt,
                            [&]() -> u64 { return ms_va_arg(ap, u64); });
  ms_va_end(ap);
  char f8[512];
  u16_to_ascii(wbuf, f8, sizeof(f8));
  int slot = -1;
  FILE* osf = os_file_of(gf, &slot);
  if (osf && slot != 1 && slot != 2) {
    fwrite(f8, 1, strlen(f8), osf);
  } else {
    trt_core_log(f8);
  }
  return n;
}


// ---- Run 96 (Outlast, telemetry 2026-12-12, 0.2.52.0) --------------------
// OLGame.exe (PE64) binds its shipped MSVCR100 surface onto the msvcrt core;
// ~48 names were missing and fell to the OS fallback, then the guest CRT
// aborted (code 3, MSVCR100+0x20ccd). OutlastLauncher.exe (PE32) named 14
// more MSVCR100 imports. Everything below is real semantics on the existing
// bridge state (FILE table, errno, localtime, allocator), not stubs.
// _purecall/_CxxThrowException bodies live below the registration tables
// (global static); these anonymous-namespace twins carry the same
// log-and-return semantics for the msvcrt core table above them.
static int TRT_GUEST_ABI crt_purecall_msvcrt(void) {
  trt_core_log("msvcrt: _purecall invoked");
  return 0;
}
static void TRT_GUEST_ABI crt_cxx_throw_msvcrt(void* obj, const void* info) {
  (void)obj; (void)info;
  trt_core_log("msvcrt: _CxxThrowException fallback reached without host EH");
}

static void TRT_GUEST_ABI crt_terminate(void) {
  trt_core_log("msvcrt: terminate() invoked");
  crt_abort();
}
static void TRT_GUEST_ABI crt_unexpected(void) {
  trt_core_log("msvcrt: unexpected() invoked");
  crt_abort();
}

// x64 std::exception layout: vtable, _Mywhat, _Mydofree (24 bytes). The
// 32-bit vc10_exception32 above must not be aliased to these QEAA forms.
struct crt_exception64 {
  void* vtbl;
  const char* what;
  i32 do_free;
  i32 pad;
};
static void* TRT_GUEST_ABI crt_exception64_ctor_msg(void* self,
                                                    const char* const* msgp,
                                                    i32 /*dofree*/) {
  if (!self) return nullptr;
  crt_exception64* e = (crt_exception64*)self;
  e->vtbl = nullptr;
  e->what = msgp ? *msgp : nullptr;
  e->do_free = 0;
  e->pad = 0;
  return self;
}
static void* TRT_GUEST_ABI crt_exception64_ctor_copy(void* self,
                                                     const void* other) {
  if (!self) return nullptr;
  if (other) memcpy(self, other, sizeof(crt_exception64));
  else memset(self, 0, sizeof(crt_exception64));
  return self;
}
static const char* TRT_GUEST_ABI crt_exception64_what(void* self) {
  if (!self) return "Unknown exception";
  const char* w = ((crt_exception64*)self)->what;
  return w ? w : "Unknown exception";
}
static void TRT_GUEST_ABI crt_exception64_dtor(void* self) { (void)self; }

// CRT fd-info data exports. __pioinfo is an array of pointers to per-fd
// ioinfo records (osfhnd first); __badioinfo points at the bad-fd record.
// Records are oversized so a guest CRT writing its own layout fields
// (osfile/pipech/lock) stays inside our allocation. osfhnd = -2 marks
// "no OS handle" until a guest CRT opens through its own path.
struct crt_ioinfo {
  i64 osfhnd;
  u8 osfile;
  u8 pipech;
  u8 pad[6];
  char lock[64];
};
static crt_ioinfo g_ioinfo[64];
static crt_ioinfo* g_pioinfo[64] = {&g_ioinfo[0], &g_ioinfo[1], &g_ioinfo[2], &g_ioinfo[3], &g_ioinfo[4], &g_ioinfo[5], &g_ioinfo[6], &g_ioinfo[7], &g_ioinfo[8], &g_ioinfo[9], &g_ioinfo[10], &g_ioinfo[11], &g_ioinfo[12], &g_ioinfo[13], &g_ioinfo[14], &g_ioinfo[15], &g_ioinfo[16], &g_ioinfo[17], &g_ioinfo[18], &g_ioinfo[19], &g_ioinfo[20], &g_ioinfo[21], &g_ioinfo[22], &g_ioinfo[23], &g_ioinfo[24], &g_ioinfo[25], &g_ioinfo[26], &g_ioinfo[27], &g_ioinfo[28], &g_ioinfo[29], &g_ioinfo[30], &g_ioinfo[31], &g_ioinfo[32], &g_ioinfo[33], &g_ioinfo[34], &g_ioinfo[35], &g_ioinfo[36], &g_ioinfo[37], &g_ioinfo[38], &g_ioinfo[39], &g_ioinfo[40], &g_ioinfo[41], &g_ioinfo[42], &g_ioinfo[43], &g_ioinfo[44], &g_ioinfo[45], &g_ioinfo[46], &g_ioinfo[47], &g_ioinfo[48], &g_ioinfo[49], &g_ioinfo[50], &g_ioinfo[51], &g_ioinfo[52], &g_ioinfo[53], &g_ioinfo[54], &g_ioinfo[55], &g_ioinfo[56], &g_ioinfo[57], &g_ioinfo[58], &g_ioinfo[59], &g_ioinfo[60], &g_ioinfo[61], &g_ioinfo[62], &g_ioinfo[63]};
static crt_ioinfo g_badioinfo_storage;
static crt_ioinfo* g_badioinfo = &g_badioinfo_storage;
static i32 g_mb_cur_max = 1;
struct crt_ioinfo_init {
  crt_ioinfo_init() {
    for (int i = 0; i < 64; ++i) g_ioinfo[i].osfhnd = -2;
    g_badioinfo_storage.osfhnd = -2;
    file_lock();
    init_files_locked();  // _iob readers must see stdin/stdout/stderr set up
    file_unlock();
  }
};
static crt_ioinfo_init g_ioinfo_init;

// Floating-point control/status word (stored state; the host FPU mode is
// not changed -- guest code reading it back sees its own writes).
static u32 g_fp_control = 0x0008001fu;  // all exceptions masked
static u32 TRT_GUEST_ABI crt__clearfp(void) { return 0; }
// run389: _fpreset reinitializes the FP package to its default
// state (all exceptions masked, round-to-nearest, 64-bit precision
// control word as stored by crt__controlfp).
static void TRT_GUEST_ABI crt__fpreset(void) {
  g_fp_control = 0x0008001fu;
}
// run389: _strrev reverses a NUL-terminated string in place and
// returns it (OnyxSchool msvcrt surface).
static char* TRT_GUEST_ABI crt__strrev(char* s) {
  if (!s) return nullptr;
  size_t n = strlen(s);
  for (size_t i = 0; i < n / 2; ++i) {
    char t = s[i]; s[i] = s[n - 1 - i]; s[n - 1 - i] = t;
  }
  return s;
}
static u32 TRT_GUEST_ABI crt__statusfp(void) { return 0; }
static u32 TRT_GUEST_ABI crt__controlfp(u32 newval, u32 mask) {
  if (mask) g_fp_control = (g_fp_control & ~mask) | (newval & mask);
  return g_fp_control;
}
static i32 TRT_GUEST_ABI crt__controlfp_s(u32* current, u32 newval, u32 mask) {
  const u32 k_valid = 0x0008001fu | 0x00040000u | 0x00000300u | 0x00030000u |
                      0x03000000u;
  if (mask & ~k_valid) {
    if (current) *current = g_fp_control;
    set_errno_from_host(EINVAL);
    return EINVAL;
  }
  if (mask) g_fp_control = (g_fp_control & ~mask) | (newval & mask);
  if (current) *current = g_fp_control;
  return 0;
}

static i32 g_thread_locale_mode = 2;  // _DISABLE_PER_THREAD_LOCALE
static i32 TRT_GUEST_ABI crt__configthreadlocale(i32 mode) {
  if (mode != 1 && mode != 2) {
    set_errno_from_host(EINVAL);
    return -1;
  }
  i32 prev = g_thread_locale_mode;
  g_thread_locale_mode = mode;
  return prev;
}

static void TRT_GUEST_ABI crt__invoke_watson(const u16* expr, const u16* func,
                                             const u16* file, u32 line,
                                             u64 /*reserved*/) {
  char e[96], f[96];
  u16_to_ascii(expr, e, sizeof(e));
  u16_to_ascii(file, f, sizeof(f));
  (void)func;
  char buf[256];
  snprintf(buf, sizeof(buf), "msvcrt: _invoke_watson: %s (%s:%u)",
           e[0] ? e : "invalid parameter", f, line);
  trt_core_log(buf);
  crt_abort();  // Watson semantics: the process does not continue
}

// _XcptFilter: the mainCRTStartup __except filter. Fatal synchronous
// exceptions execute the handler (clean exit path); the rest keep searching.
static i32 TRT_GUEST_ABI crt__XcptFilter(u32 code, void* /*ptrs*/) {
  switch (code) {
    case 0xC0000005u:  // access violation
    case 0xC0000094u:  // integer divide by zero
    case 0xC0000095u:  // integer overflow
    case 0xC00000FDu:  // stack overflow
    case 0xC000001Du:  // illegal instruction
    case 0xC0000096u:  // privileged instruction
    case 0x80000003u:  // breakpoint
      return 1;        // EXCEPTION_EXECUTE_HANDLER
    default:
      return 0;        // EXCEPTION_CONTINUE_SEARCH
  }
}

static void* g_new_handler = nullptr;
static void* TRT_GUEST_ABI crt__set_new_handler(void* h) {
  void* prev = g_new_handler;
  g_new_handler = h;
  return prev;
}
static i32 TRT_GUEST_ABI crt__callnewh(u64 size) {
  if (!g_new_handler) return 0;
  typedef i32(TRT_GUEST_ABI* pfn_newh)(u64);
  return ((pfn_newh)g_new_handler)(size);
}

// __unDName: the bridge has no MSVC demangler; return the decorated name
// without its leading '?' (type_info::name() consumers get a stable,
// unique string). Buffer/allocator contract follows the real function.
static char* TRT_GUEST_ABI crt___unDName(char* out, const char* mangled,
                                         i32 outlen, void* alloc_fn,
                                         void* /*free_fn*/, u16 /*flags*/) {
  if (!mangled) return nullptr;
  const char* src = mangled[0] == '?' ? mangled + 1 : mangled;
  u64 need = (u64)strlen(src) + 1;
  if (!out) {
    typedef void*(TRT_GUEST_ABI* pfn_alloc)(u64);
    out = alloc_fn ? (char*)((pfn_alloc)alloc_fn)(need)
                   : (char*)crt_malloc(need);
    if (!out) return nullptr;
    memcpy(out, src, (size_t)need);
    return out;
  }
  if (outlen <= 0) return nullptr;
  u64 n = need - 1 < (u64)(outlen - 1) ? need - 1 : (u64)(outlen - 1);
  memcpy(out, src, (size_t)n);
  out[n] = 0;
  return out;
}

static i32 TRT_GUEST_ABI crt__isatty(i32 fd) {
  if (fd >= 0 && fd <= 2) return 1;  // bridge std streams are the console
  int hfd = host_fd_of(fd);
  if (hfd < 0) {
    set_errno_from_host(EBADF);
    return 0;
  }
#ifdef _WIN32
  return _isatty(hfd);
#else
  return isatty(hfd);
#endif
}

static char* TRT_GUEST_ABI crt__itoa(i32 val, char* buf, i32 radix) {
  if (!buf || radix < 2 || radix > 36) return buf;
  char tmp[40];
  int i = 0;
  u32 v = val < 0 && radix == 10 ? (u32)(-(i64)val) : (u32)val;
  do {
    u32 d = v % (u32)radix;
    tmp[i++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
    v /= (u32)radix;
  } while (v);
  int o = 0;
  if (val < 0 && radix == 10) buf[o++] = '-';
  while (i > 0) buf[o++] = tmp[--i];
  buf[o] = 0;
  return buf;
}
static char* TRT_GUEST_ABI crt__ltoa(i32 val, char* buf, i32 radix) {
  return crt__itoa(val, buf, radix);
}
static i32 TRT_GUEST_ABI crt_atol(const char* s) {
  return s ? (i32)crt_strtol(s, nullptr, 10) : 0;
}

// C-locale character classes (the bridge locale is "C" throughout).
static i32 TRT_GUEST_ABI crt_isleadbyte(i32 /*c*/) { return 0; }
static i32 TRT_GUEST_ABI crt__ismbblead(u32 /*c*/) { return 0; }
static i32 TRT_GUEST_ABI crt_iswpunct(i32 c) {
  return c < 128 && ispunct(c) ? 1 : 0;
}
static i32 TRT_GUEST_ABI crt_iswprint(i32 c) {
  return c >= 0x20 && c != 0x7f ? 1 : 0;
}
static i32 TRT_GUEST_ABI crt_iswxdigit(i32 c) {
  return c < 128 && isxdigit(c) ? 1 : 0;
}
static i32 TRT_GUEST_ABI crt_wctomb(char* s, u16 wc) {
  if (!s) return 0;  // state-dependent encodings: none in C locale
  if (wc < 0x80) {
    s[0] = (char)wc;
    return 1;
  }
  set_errno_from_host(EILSEQ);
  return -1;
}
static i32 TRT_GUEST_ABI crt_mbtowc(u16* wc, const char* s, u64 n) {
  if (!s) return 0;
  if (n == 0) return -1;
  if ((u8)s[0] < 0x80) {
    if (wc) *wc = (u8)s[0];
    return s[0] ? 1 : 0;
  }
  set_errno_from_host(EILSEQ);
  return -1;
}
static i32 TRT_GUEST_ABI crt__mbscmp(const u8* a, const u8* b) {
  if (!a || !b) return a == b ? 0 : (a ? 1 : -1);
  while (*a && *a == *b) {
    ++a;
    ++b;
  }
  return (i32)*a - (i32)*b;
}

static float TRT_GUEST_ABI crt_modff(float x, float* iptr) {
  double ip = 0;
  double frac = modf((double)x, &ip);
  if (iptr) *iptr = (float)ip;
  return (float)frac;
}
static float TRT_GUEST_ABI crt_acosf(float x) { return (float)acos((double)x); }
static float TRT_GUEST_ABI crt_asinf(float x) { return (float)asin((double)x); }
static float TRT_GUEST_ABI crt_ceilf(float x) { return (float)ceil((double)x); }

// Time string family on the bridge localtime (UTC civil math).
static void crt_format_asctime(const win_tm* t, char* out, u64 cap) {
  static const char* k_day[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  static const char* k_mon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  int wday = t->tm_wday >= 0 && t->tm_wday < 7 ? t->tm_wday : 0;
  int mon = t->tm_mon >= 0 && t->tm_mon < 12 ? t->tm_mon : 0;
  snprintf(out, (size_t)cap, "%s %s %2d %02d:%02d:%02d %d\n", k_day[wday],
           k_mon[mon], t->tm_mday, t->tm_hour, t->tm_min, t->tm_sec,
           t->tm_year + 1900);
}
#if defined(_WIN32)
__declspec(thread) char t_ctime_buf[32];
#else
__thread char t_ctime_buf[32];
#endif
static char* TRT_GUEST_ABI crt_ctime(const i64* t) {
  win_tm* lt = crt__localtime64(t);
  if (!lt) return nullptr;
  crt_format_asctime(lt, t_ctime_buf, sizeof(t_ctime_buf));
  return t_ctime_buf;
}
static u16* TRT_GUEST_ABI crt__wctime(const i64* t) {
  static thread_local u16 buf[32];
  char* a = crt_ctime(t);
  if (!a) return nullptr;
  ascii_to_u16(a, buf, 32);
  return buf;
}
static char* TRT_GUEST_ABI crt__strtime(char* buf) {
  if (!buf) return nullptr;
  i64 now = crt__time64(nullptr);
  win_tm* lt = crt__localtime64(&now);
  if (!lt) {
    buf[0] = 0;
    return buf;
  }
  snprintf(buf, 16, "%02d:%02d:%02d", lt->tm_hour, lt->tm_min, lt->tm_sec);
  return buf;
}
static char* TRT_GUEST_ABI crt__strdate(char* buf) {
  if (!buf) return nullptr;
  i64 now = crt__time64(nullptr);
  win_tm* lt = crt__localtime64(&now);
  if (!lt) {
    buf[0] = 0;
    return buf;
  }
  snprintf(buf, 16, "%02d/%02d/%02d", lt->tm_mon + 1, lt->tm_mday,
           (lt->tm_year + 1900) % 100);
  return buf;
}

static char* TRT_GUEST_ABI crt__tempnam(const char* dir, const char* prefix) {
  static std::atomic<u32> counter{0};
  const char* d = dir && dir[0] ? dir : "C:\\Temp";
  const char* p = prefix && prefix[0] ? prefix : "tmp";
  char tmp[512];
  snprintf(tmp, sizeof(tmp), "%s\\%s%u%u.tmp", d, p,
           (unsigned)crt__getpid(), counter.fetch_add(1));
  u64 n = (u64)strlen(tmp) + 1;
  char* out = (char*)crt_malloc(n);
  if (out) memcpy(out, tmp, (size_t)n);
  return out;
}

// _wfullpath/_fullpath: absolutize against the bridge cwd and collapse
// "." / ".." segments textually (no filesystem access, like the real one).
static bool crt_is_abs_w(const u16* p) {
  return p && ((p[0] && p[1] == ':') || p[0] == '\\' || p[0] == '/');
}
static u16* TRT_GUEST_ABI crt__wfullpath(u16* buf, const u16* path, u64 maxlen) {
  if (!path) {
    set_errno_from_host(EINVAL);
    return nullptr;
  }
  u16 joined[1024];
  if (crt_is_abs_w(path)) {
    u64 i = 0;
    for (; path[i] && i < 1023; ++i) joined[i] = path[i];
    joined[i] = 0;
  } else {
    u16 cwd[512];
    if (!crt__wgetcwd(cwd, 512)) {
      cwd[0] = 'C'; cwd[1] = ':'; cwd[2] = '\\'; cwd[3] = 0;
    }
    u64 i = 0;
    for (; cwd[i] && i < 1000; ++i) joined[i] = cwd[i];
    if (i && joined[i - 1] != '\\' && joined[i - 1] != '/') joined[i++] = '\\';
    for (u64 j = 0; path[j] && i < 1023; ++j) joined[i++] = path[j];
    joined[i] = 0;
  }
  // Collapse segments in place via a small stack of segment offsets.
  u16 out[1024];
  u64 seg_off[128];
  int seg_n = 0;
  u64 o = 0;
  // Preserve a drive prefix ("C:") or leading separator.
  if (joined[0] && joined[1] == ':') {
    out[o++] = joined[0];
    out[o++] = ':';
  }
  u64 i = (joined[0] && joined[1] == ':') ? 2 : 0;
  while (joined[i]) {
    while (joined[i] == '\\' || joined[i] == '/') ++i;
    if (!joined[i]) break;
    u64 start = i;
    while (joined[i] && joined[i] != '\\' && joined[i] != '/') ++i;
    u64 len = i - start;
    if (len == 1 && joined[start] == '.') continue;
    if (len == 2 && joined[start] == '.' && joined[start + 1] == '.') {
      if (seg_n > 0) o = seg_off[--seg_n];
      continue;
    }
    if (seg_n < 128) seg_off[seg_n++] = o;
    out[o++] = '\\';
    for (u64 j = 0; j < len && o < 1023; ++j) out[o++] = joined[start + j];
  }
  if (o == 0 || (o == 2 && out[1] == ':')) out[o++] = '\\';
  out[o] = 0;
  if (!buf) {
    u16* p = (u16*)crt_malloc((o + 1) * 2);
    if (p) memcpy(p, out, (size_t)(o + 1) * 2);
    return p;
  }
  if (maxlen <= o) {
    set_errno_from_host(ERANGE);
    return nullptr;
  }
  memcpy(buf, out, (size_t)(o + 1) * 2);
  return buf;
}
static char* TRT_GUEST_ABI crt__fullpath(char* buf, const char* path, u64 maxlen) {
  if (!path) {
    set_errno_from_host(EINVAL);
    return nullptr;
  }
  u16 wp[512], wout[1024];
  ascii_to_u16(path, wp, 512);
  if (!crt__wfullpath(wout, wp, 1024)) return nullptr;
  char tmp[1024];
  u16_to_ascii(wout, tmp, sizeof(tmp));
  u64 len = (u64)strlen(tmp);
  if (!buf) {
    char* p = (char*)crt_malloc(len + 1);
    if (p) memcpy(p, tmp, (size_t)len + 1);
    return p;
  }
  if (maxlen <= len) {
    set_errno_from_host(ERANGE);
    return nullptr;
  }
  memcpy(buf, tmp, (size_t)len + 1);
  return buf;
}

static i32 TRT_GUEST_ABI crt__wsopen(const u16* path, i32 oflag, i32 shflag,
                                     ...) {
  (void)shflag;
  if (!path) {
    set_errno_from_host(EINVAL);
    return -1;
  }
  i32 pmode = 0;
  if (oflag & 0x0100) {
    ms_va_list ap;
    ms_va_start(ap, shflag);
    pmode = ms_va_arg(ap, i32);
    ms_va_end(ap);
  }
  char p8[512];
  u16_to_ascii(path, p8, sizeof(p8));
  return crt__open(p8, oflag, pmode);
}
static i32 TRT_GUEST_ABI crt__sopen(const char* path, i32 oflag, i32 /*shflag*/,
                                    ...) {
  if (!path) {
    set_errno_from_host(EINVAL);
    return -1;
  }
  return crt__open(path, oflag, 0);
}

// Wide argv/environ for __wgetmainargs / __winitenv.
static u16 g_wprog_name[] = {'Z', ':', '\\', 'g', 'a', 'm', 'e', '.', 'e', 'x', 'e', 0};
static u16* g_wargv_arr[2] = {g_wprog_name, nullptr};
static u16* g_wempty_env[1] = {nullptr};
static u16** g_msvcrt_winitenv = g_wempty_env;
static u16** g_msvcrt_wenviron = g_wempty_env;
static i32 TRT_GUEST_ABI crt___wgetmainargs(i32* argc, u16*** argv, u16*** env,
                                            i32 /*do_wildcard*/,
                                            void* /*start_info*/) {
  if (argc) *argc = 1;
  if (argv) *argv = g_wargv_arr;
  if (env) *env = g_wempty_env;
  return 0;
}


// ============================================================================
// Lane 3 Part 1: Wine POSIX File I/O (VFS/MSIX) & Time exports
// ============================================================================
struct win64_stat32i64 {
  u32 st_dev; u16 st_ino; u16 st_mode; i16 st_nlink; i16 st_uid; i16 st_gid;
  u16 _pad; u32 st_rdev; u32 _pad2; i64 st_size;
  i32 w_atime; i32 w_mtime; i32 w_ctime; i32 _pad3;
};
struct win_utimbuf32 { i32 actime; i32 modtime; };
struct win_utimbuf64 { i64 actime; i64 modtime; };
struct win_timeb32 { i32 time; u16 millitm; i16 timezone; i16 dstflag; };
struct win_timeb64 { i64 time; u16 millitm; i16 timezone; i16 dstflag; };
struct win_timespec32 { i32 tv_sec; i32 tv_nsec; };
struct win_timespec64 { i64 tv_sec; i32 tv_nsec; i32 _pad; };

static std::atomic<i32> g_msvcrt_umask{0};
static std::atomic<i32> g_msvcrt_drive{3};
static std::atomic<i32> g_msvcrt_mbcp{1252};
static std::atomic<u32> g_msvcrt_mktemp_seq{1};
static i32 g_msvcrt_dstbias = 0;

static i32 TRT_GUEST_ABI crt__wopen(const u16* path, i32 oflags, ...) {
  if (!path) { set_errno_from_host(EINVAL); return -1; }
  i32 pmode = 0;
  if (oflags & 0x0100) {
    ms_va_list ap; ms_va_start(ap, oflags); pmode = ms_va_arg(ap, i32); ms_va_end(ap);
  }
  char p8[1024]; trt_utf16_to_utf8(path, p8, sizeof(p8));
  return crt__open(p8, oflags, pmode);
}
static i32 TRT_GUEST_ABI crt__sopen_s(i32* pfh, const char* path, i32 oflag, i32, i32 pmode) {
  if (!pfh) { set_errno_from_host(EINVAL); return EINVAL; }
  *pfh = -1;
  if (!path) { set_errno_from_host(EINVAL); return EINVAL; }
  i32 fd = crt__open(path, oflag, pmode);
  if (fd < 0) return t_msvcrt_errno ? t_msvcrt_errno : ENOENT;
  *pfh = fd; return 0;
}
static i32 TRT_GUEST_ABI crt__wsopen_s(i32* pfh, const u16* path, i32 oflag, i32 shflag, i32 pmode) {
  if (!pfh) { set_errno_from_host(EINVAL); return EINVAL; }
  *pfh = -1;
  if (!path) { set_errno_from_host(EINVAL); return EINVAL; }
  char p8[1024]; trt_utf16_to_utf8(path, p8, sizeof(p8));
  return crt__sopen_s(pfh, p8, oflag, shflag, pmode);
}
static i32 TRT_GUEST_ABI crt__creat(const char* path, i32 pmode) { return crt__open(path, 0x0302, pmode); }
static i32 TRT_GUEST_ABI crt__wcreat(const u16* path, i32 pmode) { return crt__wopen(path, 0x0302, pmode); }
static i32 TRT_GUEST_ABI crt__tell(i32 gfd) { i64 p = crt__telli64(gfd); return p < 0 ? -1 : (i32)p; }
static i32 TRT_GUEST_ABI crt__eof(i32 gfd) {
  if (host_fd_of(gfd) < 0) { set_errno_from_host(EBADF); return -1; }
  i64 pos = crt__telli64(gfd), len = crt__filelengthi64(gfd);
  if (pos < 0 || len < 0) { set_errno_from_host(EBADF); return -1; }
  return pos >= len ? 1 : 0;
}
static i32 TRT_GUEST_ABI crt__commit(i32 gfd) {
  int hfd = host_fd_of(gfd);
  if (hfd < 0) { set_errno_from_host(EBADF); return -1; }
#ifdef _WIN32
  int r = ::_commit(hfd);
#else
  int r = ::fsync(hfd);
  if (r != 0 && (errno == EINVAL || errno == EROFS)) r = 0;
#endif
  if (r != 0) { set_errno_from_host(errno ? errno : EBADF); return -1; }
  return 0;
}
static i32 TRT_GUEST_ABI crt__chsize_s(i32 gfd, i64 size) {
  if (size < 0) { set_errno_from_host(EINVAL); return EINVAL; }
  int hfd = host_fd_of(gfd);
  if (hfd < 0) { set_errno_from_host(EBADF); return EBADF; }
#ifdef _WIN32
  errno_t r = ::_chsize_s(hfd, size);
  if (r != 0) set_errno_from_host(r);
  return (i32)r;
#else
  if (::ftruncate(hfd, (off_t)size) != 0) { int e = errno ? errno : EIO; set_errno_from_host(e); return e; }
  return 0;
#endif
}
static i32 TRT_GUEST_ABI crt__locking(i32 gfd, i32 mode, i32 nbytes) {
  int hfd = host_fd_of(gfd);
  if (hfd < 0) { set_errno_from_host(EBADF); return -1; }
  if (mode < 0 || mode > 4 || nbytes < 0) { set_errno_from_host(EINVAL); return -1; }
#ifdef _WIN32
  int r = ::_locking(hfd, mode, (long)nbytes);
  if (r != 0) set_errno_from_host(errno ? errno : EACCES);
  return r;
#else
  struct flock fl; memset(&fl, 0, sizeof(fl));
  fl.l_whence = SEEK_CUR; fl.l_start = 0; fl.l_len = (off_t)nbytes;
  fl.l_type = (mode == 0) ? F_UNLCK : F_WRLCK;
  int cmd = (mode == 1 || mode == 3) ? F_SETLKW : F_SETLK;
  if (::fcntl(hfd, cmd, &fl) != 0) {
    if (errno == EINVAL || errno == ENOLCK || errno == EOPNOTSUPP) return 0;
    set_errno_from_host(errno); return -1;
  }
  return 0;
#endif
}
static i32 TRT_GUEST_ABI crt__dup2(i32 fd1, i32 fd2) {
  if (fd1 < 0 || fd1 >= k_max_files || fd2 < 0 || fd2 >= k_max_files) { set_errno_from_host(EBADF); return -1; }
  file_lock(); init_files_locked();
  int h1 = g_os_fds[fd1];
  if (h1 < 0 && g_os_files[fd1]) h1 = fileno(g_os_files[fd1]);
  file_unlock();
  if (h1 < 0) { set_errno_from_host(EBADF); return -1; }
  if (fd1 == fd2) return 0;
#ifdef _WIN32
  int nh = ::_dup(h1);
#else
  int nh = ::dup(h1);
#endif
  if (nh < 0) { set_errno_from_host(errno ? errno : EBADF); return -1; }
  file_lock(); init_files_locked();
  FILE* os = (fd2 >= 3) ? g_os_files[fd2] : nullptr;
  int of = (fd2 >= 3) ? g_os_fds[fd2] : -1;
  g_os_files[fd2] = nullptr; g_os_fds[fd2] = nh; g_os_textmode[fd2] = g_os_textmode[fd1];
  file_unlock();
  if (os) trt_crt_close_host(os, -1, nullptr); else if (of >= 0) trt_crt_close_host(nullptr, of, nullptr);
  return 0;
}
static i32 TRT_GUEST_ABI crt__pipe(i32* pfds, u32 psize, i32 textmode) {
  if (!pfds) { set_errno_from_host(EINVAL); return -1; }
  int h[2] = {-1, -1};
#ifdef _WIN32
  if (::_pipe(h, psize ? psize : 4096u, textmode) != 0) { set_errno_from_host(errno ? errno : EMFILE); return -1; }
#else
  (void)psize;
  if (::pipe(h) != 0) { set_errno_from_host(errno ? errno : EMFILE); return -1; }
#endif
  const i32 tm = (textmode & 0x4000) ? 0x4000 : 0x8000;
  int s0 = alloc_file_slot(nullptr, h[0], tm), s1 = (s0 >= 0) ? alloc_file_slot(nullptr, h[1], tm) : -1;
  if (s0 < 0 || s1 < 0) {
    if (s0 >= 0) crt__close(s0); else trt_crt_close_host(nullptr, h[0], nullptr);
    if (s1 >= 0) crt__close(s1); else trt_crt_close_host(nullptr, h[1], nullptr);
    set_errno_from_host(EMFILE); return -1;
  }
  pfds[0] = s0; pfds[1] = s1; return 0;
}
static i32 TRT_GUEST_ABI crt__umask(i32 pmode) { return g_msvcrt_umask.exchange(pmode & 0x0180); }
static i32 TRT_GUEST_ABI crt__umask_s(i32 mode, i32* old_mode) {
  if (!old_mode) { set_errno_from_host(EINVAL); return EINVAL; }
  *old_mode = g_msvcrt_umask.exchange(mode & 0x0180); return 0;
}
static i32 stat32i64_path_impl(const char* p8, const u16* p16, win64_stat32i64* o) {
  if ((!p8 && !p16) || !o) { set_errno_from_host(EINVAL); return -1; }
  char host[1024]; resolve_guest_path(p8, p16, false, host, sizeof(host));
#ifdef _WIN32
  struct _stat64 st; if (::_stat64(host, &st) != 0) { set_errno_from_host(errno); return -1; }
#else
  struct stat st; if (::stat(host, &st) != 0) { set_errno_from_host(errno); return -1; }
#endif
  memset(o, 0, sizeof(*o));
  o->st_mode = (u16)st.st_mode; o->st_nlink = (i16)st.st_nlink; o->st_size = (i64)st.st_size;
  o->w_atime = (i32)st.st_atime; o->w_mtime = (i32)st.st_mtime; o->w_ctime = (i32)st.st_ctime;
  return 0;
}
static i32 TRT_GUEST_ABI crt__stat32i64(const char* p, win64_stat32i64* o) { return stat32i64_path_impl(p, nullptr, o); }
static i32 TRT_GUEST_ABI crt__wstat32i64(const u16* p, win64_stat32i64* o) { return stat32i64_path_impl(nullptr, p, o); }
static i32 TRT_GUEST_ABI crt__fstat64i32(i32 gfd, win64_stat64i32* o) {
  int hfd = host_fd_of(gfd);
  if (hfd < 0 || !o) { set_errno_from_host(!o ? EINVAL : EBADF); return -1; }
#ifdef _WIN32
  struct _stat64 st; if (::_fstat64(hfd, &st) != 0) { set_errno_from_host(errno); return -1; }
#else
  struct stat st; if (::fstat(hfd, &st) != 0) { set_errno_from_host(errno); return -1; }
#endif
  memset(o, 0, sizeof(*o));
  o->st_mode = (u16)st.st_mode; o->st_nlink = (i16)st.st_nlink; o->st_size = (i32)st.st_size;
  o->w_atime = (i64)st.st_atime; o->w_mtime = (i64)st.st_mtime; o->w_ctime = (i64)st.st_ctime;
  return 0;
}
static i32 TRT_GUEST_ABI crt__fstat32i64(i32 gfd, win64_stat32i64* o) {
  int hfd = host_fd_of(gfd);
  if (hfd < 0 || !o) { set_errno_from_host(!o ? EINVAL : EBADF); return -1; }
#ifdef _WIN32
  struct _stat64 st; if (::_fstat64(hfd, &st) != 0) { set_errno_from_host(errno); return -1; }
#else
  struct stat st; if (::fstat(hfd, &st) != 0) { set_errno_from_host(errno); return -1; }
#endif
  memset(o, 0, sizeof(*o));
  o->st_mode = (u16)st.st_mode; o->st_nlink = (i16)st.st_nlink; o->st_size = (i64)st.st_size;
  o->w_atime = (i32)st.st_atime; o->w_mtime = (i32)st.st_mtime; o->w_ctime = (i32)st.st_ctime;
  return 0;
}
static i32 utime_path_impl(const char* p8, const u16* p16, bool has, i64 at, i64 mt) {
  if (!p8 && !p16) { set_errno_from_host(EINVAL); return -1; }
  char host[1024]; resolve_guest_path(p8, p16, true, host, sizeof(host));
#ifdef _WIN32
  struct __utimbuf64 ub{at, mt}; int r = ::_utime64(host, has ? &ub : nullptr);
#else
  struct utimbuf ub{(time_t)at, (time_t)mt}; int r = ::utime(host, has ? &ub : nullptr);
#endif
  if (r != 0) { set_errno_from_host(errno ? errno : ENOENT); return -1; }
  return 0;
}
static i32 TRT_GUEST_ABI crt__utime64(const char* p, const win_utimbuf64* t) { return utime_path_impl(p, nullptr, t != nullptr, t ? t->actime : 0, t ? t->modtime : 0); }
static i32 TRT_GUEST_ABI crt__utime32(const char* p, const win_utimbuf32* t) { return utime_path_impl(p, nullptr, t != nullptr, t ? (i64)t->actime : 0, t ? (i64)t->modtime : 0); }
static i32 TRT_GUEST_ABI crt__wutime64(const u16* p, const win_utimbuf64* t) { return utime_path_impl(nullptr, p, t != nullptr, t ? t->actime : 0, t ? t->modtime : 0); }
static i32 TRT_GUEST_ABI crt__wutime32(const u16* p, const win_utimbuf32* t) { return utime_path_impl(nullptr, p, t != nullptr, t ? (i64)t->actime : 0, t ? (i64)t->modtime : 0); }
static i32 futime_impl(i32 gfd, bool has, i64 at, i64 mt) {
  int hfd = host_fd_of(gfd);
  if (hfd < 0) { set_errno_from_host(EBADF); return -1; }
#ifdef _WIN32
  struct __utimbuf64 ub{at, mt}; int r = ::_futime64(hfd, has ? &ub : nullptr);
#else
  struct timespec ts[2] = {{(time_t)at, 0}, {(time_t)mt, 0}};
  int r = ::futimens(hfd, has ? ts : nullptr);
#endif
  if (r != 0) { set_errno_from_host(errno ? errno : EBADF); return -1; }
  return 0;
}
static i32 TRT_GUEST_ABI crt__futime64(i32 gfd, const win_utimbuf64* t) { return futime_impl(gfd, t != nullptr, t ? t->actime : 0, t ? t->modtime : 0); }
static i32 TRT_GUEST_ABI crt__futime32(i32 gfd, const win_utimbuf32* t) { return futime_impl(gfd, t != nullptr, t ? (i64)t->actime : 0, t ? (i64)t->modtime : 0); }
static i32 TRT_GUEST_ABI crt__access_s(const char* p, i32 mode) {
  if (!p) { set_errno_from_host(EINVAL); return EINVAL; }
  return access_path_impl(p, nullptr, mode) == 0 ? 0 : (t_msvcrt_errno ? t_msvcrt_errno : ENOENT);
}
static i32 TRT_GUEST_ABI crt__waccess_s(const u16* p, i32 mode) {
  if (!p) { set_errno_from_host(EINVAL); return EINVAL; }
  return access_path_impl(nullptr, p, mode) == 0 ? 0 : (t_msvcrt_errno ? t_msvcrt_errno : ENOENT);
}
static i32 TRT_GUEST_ABI crt__getdrive(void) { return g_msvcrt_drive.load(); }
static i32 TRT_GUEST_ABI crt__chdrive(i32 d) { if (d < 1 || d > 26) { set_errno_from_host(EACCES); return -1; } g_msvcrt_drive.store(d); return 0; }
static u32 TRT_GUEST_ABI crt__getdrives(void) { return (1u << 2) | (1u << 25); }
static char* TRT_GUEST_ABI crt__getdcwd(i32, char* b, i32 m) { return crt__getcwd(b, m); }
static u16* TRT_GUEST_ABI crt__wgetdcwd(i32, u16* b, i32 m) { return crt__wgetcwd(b, m); }
static i32 TRT_GUEST_ABI crt__splitpath_s(const char* path, char* drv, u64 dsz, char* dir, u64 dirsz, char* fn, u64 fsz, char* ext, u64 esz) {
  if (!path) { set_errno_from_host(EINVAL); return EINVAL; }
  auto put = [](char* d, u64 c, const char* s, size_t n) -> bool {
    if (!d) return true;
    if (c == 0 || n + 1 > c) { if (c) d[0] = 0; return false; }
    if (n) memcpy(d, s, n);
    d[n] = 0; return true;
  };
  const char* p = path; const char* ds = p; size_t dn = 0;
  if (p[0] && p[1] == ':') { dn = 2; p += 2; }
  const char* sep = nullptr;
  for (const char* q = p; *q; ++q) if (*q == '\\' || *q == '/') sep = q;
  const char* dirs = p; size_t dirn = sep ? (size_t)(sep - p + 1) : 0;
  const char* base = sep ? (sep + 1) : p;
  const char* dot = strrchr(base, '.'); size_t bl = strlen(base);
  size_t fnn = dot ? (size_t)(dot - base) : bl;
  if (!put(drv, dsz, ds, dn) || !put(dir, dirsz, dirs, dirn) || !put(fn, fsz, base, fnn) || !put(ext, esz, dot ? dot : "", dot ? strlen(dot) : 0)) {
    set_errno_from_host(ERANGE); return ERANGE;
  }
  return 0;
}
static void TRT_GUEST_ABI crt__splitpath(const char* p, char* d, char* dir, char* fn, char* ext) {
  crt__splitpath_s(p, d, d ? 3 : 0, dir, dir ? 256 : 0, fn, fn ? 256 : 0, ext, ext ? 256 : 0);
}
static i32 TRT_GUEST_ABI crt__wsplitpath_s(const u16* path, u16* drv, u64 dsz, u16* dir, u64 dirsz, u16* fn, u64 fsz, u16* ext, u64 esz) {
  if (!path) { set_errno_from_host(EINVAL); return EINVAL; }
  auto put = [](u16* d, u64 c, const u16* s, size_t n) -> bool {
    if (!d) return true;
    if (c == 0 || n + 1 > c) { if (c) d[0] = 0; return false; }
    if (n) memcpy(d, s, n * sizeof(u16));
    d[n] = 0; return true;
  };
  const u16* p = path; const u16* ds = p; size_t dn = 0;
  if (p[0] && p[1] == ':') { dn = 2; p += 2; }
  const u16* sep = nullptr;
  for (const u16* q = p; *q; ++q) if (*q == '\\' || *q == '/') sep = q;
  const u16* dirs = p; size_t dirn = sep ? (size_t)(sep - p + 1) : 0;
  const u16* base = sep ? (sep + 1) : p;
  const u16* dot = nullptr; size_t bl = 0;
  for (; base[bl]; ++bl) if (base[bl] == '.') dot = base + bl;
  size_t fnn = dot ? (size_t)(dot - base) : bl;
  if (!put(drv, dsz, ds, dn) || !put(dir, dirsz, dirs, dirn) || !put(fn, fsz, base, fnn) || !put(ext, esz, dot ? dot : base + bl, dot ? bl - fnn : 0)) {
    set_errno_from_host(ERANGE); return ERANGE;
  }
  return 0;
}
static i32 TRT_GUEST_ABI crt__wmakepath_s(u16* out, u64 cap, const u16* drv, const u16* dir, const u16* fn, const u16* ext) {
  if (!out || cap == 0) { set_errno_from_host(EINVAL); return EINVAL; }
  u64 pos = 0;
  auto pc = [&](u16 c) { if (pos + 1 >= cap) return false; out[pos++] = c; return true; };
  auto ps = [&](const u16* s) { if (!s) return true; for (; *s; ++s) if (!pc(*s)) return false; return true; };
  bool ok = true;
  if (drv && drv[0]) ok = ok && pc(drv[0]) && pc(':');
  if (ok && dir && dir[0]) { ok = ps(dir); if (ok && pos > 0 && out[pos - 1] != '\\' && out[pos - 1] != '/') ok = pc('\\'); }
  if (ok) ok = ps(fn);
  if (ok && ext && ext[0]) { if (ext[0] != '.') ok = pc('.'); if (ok) ok = ps(ext); }
  if (!ok) { out[0] = 0; set_errno_from_host(ERANGE); return ERANGE; }
  out[pos] = 0; return 0;
}
static void TRT_GUEST_ABI crt__makepath(char* out, const char* drv, const char* dir, const char* fn, const char* ext) {
  if (!out) return;
  size_t pos = 0;
  auto ps = [&](const char* s) { if (!s) return; while (*s && pos < 259) out[pos++] = *s++; };
  if (drv && drv[0]) { out[pos++] = drv[0]; if (pos < 259) out[pos++] = ':'; }
  if (dir && dir[0]) { ps(dir); if (pos > 0 && out[pos - 1] != '\\' && out[pos - 1] != '/' && pos < 259) out[pos++] = '\\'; }
  ps(fn);
  if (ext && ext[0]) { if (ext[0] != '.' && pos < 259) out[pos++] = '.'; ps(ext); }
  out[pos] = '\0';
}
static void TRT_GUEST_ABI crt__wmakepath(u16* out, const u16* d, const u16* dir, const u16* fn, const u16* ext) { crt__wmakepath_s(out, 260, d, dir, fn, ext); }
static i32 TRT_GUEST_ABI crt__mktemp_s(char* tmpl, u64 size) {
  if (!tmpl || size == 0) { set_errno_from_host(EINVAL); return EINVAL; }
  size_t len = strnlen(tmpl, (size_t)size);
  if (len == (size_t)size || len < 6) { set_errno_from_host(EINVAL); return EINVAL; }
  for (size_t i = len - 6; i < len; ++i) if (tmpl[i] != 'X') { set_errno_from_host(EINVAL); return EINVAL; }
  char tag[8]; snprintf(tag, sizeof(tag), "%06u", (unsigned)(g_msvcrt_mktemp_seq.fetch_add(1) % 1000000u));
  memcpy(tmpl + len - 6, tag, 6); return 0;
}
static char* TRT_GUEST_ABI crt__mktemp(char* t) { return (t && crt__mktemp_s(t, strlen(t) + 1) == 0) ? t : nullptr; }
static i32 TRT_GUEST_ABI crt__wmktemp_s(u16* tmpl, u64 size) {
  if (!tmpl || size == 0) { set_errno_from_host(EINVAL); return EINVAL; }
  size_t len = 0; while (len < size && tmpl[len]) ++len;
  if (len == size || len < 6) { set_errno_from_host(EINVAL); return EINVAL; }
  for (size_t i = len - 6; i < len; ++i) if (tmpl[i] != 'X') { set_errno_from_host(EINVAL); return EINVAL; }
  char tag[8]; snprintf(tag, sizeof(tag), "%06u", (unsigned)(g_msvcrt_mktemp_seq.fetch_add(1) % 1000000u));
  for (int i = 0; i < 6; ++i) tmpl[len - 6 + i] = (u16)(u8)tag[i];
  return 0;
}
static u16* TRT_GUEST_ABI crt__wmktemp(u16* t) {
  if (!t) { set_errno_from_host(EINVAL); return nullptr; }
  size_t l = 0; while (t[l]) ++l;
  return crt__wmktemp_s(t, l + 1) == 0 ? t : nullptr;
}
static u16* TRT_GUEST_ABI crt__wtempnam(const u16* dir, const u16* pfx) {
  char d8[512] = {0}, p8[256] = {0};
  if (dir) trt_utf16_to_utf8(dir, d8, sizeof(d8));
  if (pfx) trt_utf16_to_utf8(pfx, p8, sizeof(p8));
  char* r = crt__tempnam(dir ? d8 : nullptr, pfx ? p8 : nullptr);
  if (!r) return nullptr;
  size_t n = strlen(r);
  u16* out = (u16*)crt_malloc((n + 1) * sizeof(u16));
  if (out) for (size_t i = 0; i <= n; ++i) out[i] = (u16)(u8)r[i];
  crt_free(r); return out;
}

// ---- Lane 3 Part 2: Time & C99/C11/POSIX Math ------------------------------
static i32 TRT_GUEST_ABI crt__time32(i32* t) { i64 n = crt__time64(nullptr); if (t) *t = (i32)n; return (i32)n; }
static double TRT_GUEST_ABI crt_difftime(i64 t1, i64 t0) { return (double)(t1 - t0); }
static double TRT_GUEST_ABI crt__difftime32(i32 t1, i32 t0) { return (double)((i64)t1 - (i64)t0); }
static i32 TRT_GUEST_ABI crt__localtime64_s(win_tm* out, const i64* t) {
  if (!out || !t) { set_errno_from_host(EINVAL); return EINVAL; }
  int err = 0;
  if (trt_crt_localtime64_fill(t, (trt_crt_tm*)out, &err) != 0) { int e = err ? err : EINVAL; set_errno_from_host(e); return e; }
  return 0;
}
static win_tm* TRT_GUEST_ABI crt__localtime32(const i32* t) {
  if (!t) { set_errno_from_host(EINVAL); return nullptr; }
  i64 t64 = (i64)*t; return crt__localtime64(&t64);
}
static i32 TRT_GUEST_ABI crt__localtime32_s(win_tm* out, const i32* t) {
  if (!out || !t) { set_errno_from_host(EINVAL); return EINVAL; }
  i64 t64 = (i64)*t; return crt__localtime64_s(out, &t64);
}
static win_tm* TRT_GUEST_ABI crt__gmtime32(const i32* t) {
  if (!t) { set_errno_from_host(EINVAL); return nullptr; }
  i64 t64 = (i64)*t; return crt__gmtime64(&t64);
}
static i32 TRT_GUEST_ABI crt__gmtime64_s(win_tm* out, const i64* t) {
  if (!out || !t) { set_errno_from_host(EINVAL); return EINVAL; }
  if (trt_crt_gmtime64_fill(t, (trt_crt_tm*)out) != 0) { set_errno_from_host(EINVAL); return EINVAL; }
  return 0;
}
static i32 TRT_GUEST_ABI crt__gmtime32_s(win_tm* out, const i32* t) {
  if (!out || !t) { set_errno_from_host(EINVAL); return EINVAL; }
  i64 t64 = (i64)*t; return crt__gmtime64_s(out, &t64);
}
static i32 TRT_GUEST_ABI crt__mktime32(win_tm* tm_in) {
  i64 r = crt_mktime(tm_in); return (r < 0 || r > 0x7FFFFFFFLL) ? -1 : (i32)r;
}
static i64 TRT_GUEST_ABI crt__mkgmtime64(win_tm* tm_in) {
  int err = 0; i64 r = trt_crt_mkgmtime64((trt_crt_tm*)tm_in, &err);
  if (err) set_errno_from_host(err); return r;
}
static i32 TRT_GUEST_ABI crt__mkgmtime32(win_tm* tm_in) {
  i64 r = crt__mkgmtime64(tm_in); return (r < 0 || r > 0x7FFFFFFFLL) ? -1 : (i32)r;
}
static char* TRT_GUEST_ABI crt__ctime32(const i32* t) {
  if (!t) { set_errno_from_host(EINVAL); return nullptr; }
  i64 t64 = (i64)*t; return crt_ctime(&t64);
}
static i32 TRT_GUEST_ABI crt__ctime64_s(char* buf, u64 cap, const i64* t) {
  if (!buf || cap < 26 || !t) { if (buf && cap) buf[0] = 0; set_errno_from_host(EINVAL); return EINVAL; }
  win_tm lt; i32 rc = crt__localtime64_s(&lt, t);
  if (rc != 0) { buf[0] = 0; return rc; }
  crt_format_asctime(&lt, buf, cap); return 0;
}
static i32 TRT_GUEST_ABI crt__ctime32_s(char* buf, u64 cap, const i32* t) {
  if (!t) { if (buf && cap) buf[0] = 0; set_errno_from_host(EINVAL); return EINVAL; }
  i64 t64 = (i64)*t; return crt__ctime64_s(buf, cap, &t64);
}
static u16* TRT_GUEST_ABI crt__wctime32(const i32* t) {
  if (!t) { set_errno_from_host(EINVAL); return nullptr; }
  i64 t64 = (i64)*t; return crt__wctime(&t64);
}
static i32 TRT_GUEST_ABI crt__wctime64_s(u16* buf, u64 cap, const i64* t) {
  if (!buf || cap < 26 || !t) { if (buf && cap) buf[0] = 0; set_errno_from_host(EINVAL); return EINVAL; }
  char tmp[32]; i32 rc = crt__ctime64_s(tmp, sizeof(tmp), t);
  if (rc != 0) { buf[0] = 0; return rc; }
  for (int i = 0; i < 26; ++i) buf[i] = (u16)(u8)tmp[i];
  return 0;
}
static i32 TRT_GUEST_ABI crt__wctime32_s(u16* buf, u64 cap, const i32* t) {
  if (!t) { if (buf && cap) buf[0] = 0; set_errno_from_host(EINVAL); return EINVAL; }
  i64 t64 = (i64)*t; return crt__wctime64_s(buf, cap, &t64);
}
static i32 TRT_GUEST_ABI crt_asctime_s(char* buf, u64 cap, const win_tm* t) {
  if (!buf || cap < 26 || !t) { if (buf && cap) buf[0] = 0; set_errno_from_host(EINVAL); return EINVAL; }
  crt_format_asctime(t, buf, cap); return 0;
}
static u16* TRT_GUEST_ABI crt__wasctime(const win_tm* t) {
  static thread_local u16 wbuf[32];
  if (!t) { set_errno_from_host(EINVAL); return nullptr; }
  char tmp[32]; crt_format_asctime(t, tmp, sizeof(tmp));
  for (int i = 0; i < 26; ++i) wbuf[i] = (u16)(u8)tmp[i];
  return wbuf;
}
static i32 TRT_GUEST_ABI crt__wasctime_s(u16* buf, u64 cap, const win_tm* t) {
  if (!buf || cap < 26 || !t) { if (buf && cap) buf[0] = 0; set_errno_from_host(EINVAL); return EINVAL; }
  char tmp[32]; crt_format_asctime(t, tmp, sizeof(tmp));
  for (int i = 0; i < 26; ++i) buf[i] = (u16)(u8)tmp[i];
  return 0;
}
static i32 TRT_GUEST_ABI crt__ftime64_s(win_timeb64* tb) {
  if (!tb) { set_errno_from_host(EINVAL); return EINVAL; }
  auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  tb->time = (i64)(ms / 1000); tb->millitm = (u16)(ms % 1000);
  tb->timezone = (i16)(g_msvcrt_timezone / 60); tb->dstflag = (i16)(g_msvcrt_daylight ? 1 : 0);
  return 0;
}
static void TRT_GUEST_ABI crt__ftime64(win_timeb64* tb) { crt__ftime64_s(tb); }
static i32 TRT_GUEST_ABI crt__ftime32_s(win_timeb32* tb) {
  if (!tb) { set_errno_from_host(EINVAL); return EINVAL; }
  win_timeb64 b; crt__ftime64_s(&b);
  tb->time = (i32)b.time; tb->millitm = b.millitm; tb->timezone = b.timezone; tb->dstflag = b.dstflag;
  return 0;
}
static void TRT_GUEST_ABI crt__ftime32(win_timeb32* tb) { crt__ftime32_s(tb); }
static i32 TRT_GUEST_ABI crt__get_timezone(i32* o) { if (!o) { set_errno_from_host(EINVAL); return EINVAL; } *o = g_msvcrt_timezone; return 0; }
static i32 TRT_GUEST_ABI crt__get_daylight(i32* o) { if (!o) { set_errno_from_host(EINVAL); return EINVAL; } *o = g_msvcrt_daylight; return 0; }
static i32 TRT_GUEST_ABI crt__get_dstbias(i32* o) { if (!o) { set_errno_from_host(EINVAL); return EINVAL; } *o = g_msvcrt_dstbias; return 0; }
static i32 TRT_GUEST_ABI crt__get_tzname(u64* ret, char* buf, u64 cap, i32 idx) {
  if (!ret || (idx != 0 && idx != 1) || (buf && cap == 0)) { set_errno_from_host(EINVAL); return EINVAL; }
  const char* src = g_msvcrt_tzname[idx] ? g_msvcrt_tzname[idx] : "UTC";
  size_t need = strlen(src) + 1; *ret = need;
  if (!buf) return 0;
  if (need > cap) { memcpy(buf, src, cap - 1); buf[cap - 1] = 0; set_errno_from_host(ERANGE); return ERANGE; }
  memcpy(buf, src, need); return 0;
}
static i32 TRT_GUEST_ABI crt__timespec64_get(win_timespec64* ts, i32 base) {
  if (!ts || base != 1) return 0;
  auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  ts->tv_sec = (i64)(ns / 1000000000LL); ts->tv_nsec = (i32)(ns % 1000000000LL); ts->_pad = 0;
  return base;
}
static i32 TRT_GUEST_ABI crt__timespec32_get(win_timespec32* ts, i32 base) {
  if (!ts || base != 1) return 0;
  win_timespec64 b; if (!crt__timespec64_get(&b, base)) return 0;
  ts->tv_sec = (i32)b.tv_sec; ts->tv_nsec = b.tv_nsec; return base;
}
static u64 TRT_GUEST_ABI crt__strftime_l(char* b, u64 m, const char* f, const win_tm* t, void*) { return crt_strftime(b, m, f, t); }
static u64 TRT_GUEST_ABI crt__wcsftime_l(u16* b, u64 m, const u16* f, const win_tm* t, void*) { return crt_wcsftime(b, m, f, t); }

// ---- C99 / C11 / POSIX Math ------------------------------------------------
static double TRT_GUEST_ABI crt_cbrt(double x) { return ::cbrt(x); }
static float  TRT_GUEST_ABI crt_cbrtf(float x) { return ::cbrtf(x); }
static double TRT_GUEST_ABI crt_expm1(double x) { return ::expm1(x); }
static float  TRT_GUEST_ABI crt_expm1f(float x) { return ::expm1f(x); }
static double TRT_GUEST_ABI crt_log1p(double x) { return ::log1p(x); }
static float  TRT_GUEST_ABI crt_log1pf(float x) { return ::log1pf(x); }
static float  TRT_GUEST_ABI crt_log2f(float x) { return ::log2f(x); }
static double TRT_GUEST_ABI crt_acosh(double x) { return ::acosh(x); }
static float  TRT_GUEST_ABI crt_acoshf(float x) { return ::acoshf(x); }
static double TRT_GUEST_ABI crt_asinh(double x) { return ::asinh(x); }
static float  TRT_GUEST_ABI crt_asinhf(float x) { return ::asinhf(x); }
static double TRT_GUEST_ABI crt_atanh(double x) { return ::atanh(x); }
static float  TRT_GUEST_ABI crt_atanhf(float x) { return ::atanhf(x); }
static double TRT_GUEST_ABI crt_erf(double x) { return ::erf(x); }
static float  TRT_GUEST_ABI crt_erff(float x) { return ::erff(x); }
static double TRT_GUEST_ABI crt_erfc(double x) { return ::erfc(x); }
static float  TRT_GUEST_ABI crt_erfcf(float x) { return ::erfcf(x); }
static double TRT_GUEST_ABI crt_tgamma(double x) { return ::tgamma(x); }
static float  TRT_GUEST_ABI crt_tgammaf(float x) { return ::tgammaf(x); }
static double TRT_GUEST_ABI crt_lgamma(double x) { return ::lgamma(x); }
static float  TRT_GUEST_ABI crt_lgammaf(float x) { return ::lgammaf(x); }
static double TRT_GUEST_ABI crt_fma(double a, double b, double c) { return ::fma(a, b, c); }
static float  TRT_GUEST_ABI crt_fmaf(float a, float b, float c) { return ::fmaf(a, b, c); }
static double TRT_GUEST_ABI crt_fmax(double a, double b) { return ::fmax(a, b); }
static float  TRT_GUEST_ABI crt_fmaxf(float a, float b) { return ::fmaxf(a, b); }
static double TRT_GUEST_ABI crt_fmin(double a, double b) { return ::fmin(a, b); }
static float  TRT_GUEST_ABI crt_fminf(float a, float b) { return ::fminf(a, b); }
static double TRT_GUEST_ABI crt_fdim(double a, double b) { return ::fdim(a, b); }
static float  TRT_GUEST_ABI crt_fdimf(float a, float b) { return ::fdimf(a, b); }
static double TRT_GUEST_ABI crt_remquo(double x, double y, i32* q) { int qi = 0; double r = ::remquo(x, y, &qi); if (q) *q = qi; return r; }
static float  TRT_GUEST_ABI crt_remquof(float x, float y, i32* q) { int qi = 0; float r = ::remquof(x, y, &qi); if (q) *q = qi; return r; }
static double TRT_GUEST_ABI crt_remainder(double x, double y) { return ::remainder(x, y); }
static float  TRT_GUEST_ABI crt_remainderf(float x, float y) { return ::remainderf(x, y); }
static double TRT_GUEST_ABI crt_nextafter(double x, double y) { return ::nextafter(x, y); }
static float  TRT_GUEST_ABI crt_nextafterf(float x, float y) { return ::nextafterf(x, y); }
static double TRT_GUEST_ABI crt_copysign(double x, double y) { return ::copysign(x, y); }
static float  TRT_GUEST_ABI crt_copysignf(float x, float y) { return ::copysignf(x, y); }
static double TRT_GUEST_ABI crt_scalbn(double x, i32 n) { return ::scalbn(x, n); }
static float  TRT_GUEST_ABI crt_scalbnf(float x, i32 n) { return ::scalbnf(x, n); }
static double TRT_GUEST_ABI crt_scalbln(double x, i32 n) { return ::scalbln(x, (long)n); }
static float  TRT_GUEST_ABI crt_scalblnf(float x, i32 n) { return ::scalblnf(x, (long)n); }
static i32    TRT_GUEST_ABI crt_ilogb(double x) { return (i32)::ilogb(x); }
static i32    TRT_GUEST_ABI crt_ilogbf(float x) { return (i32)::ilogbf(x); }
static double TRT_GUEST_ABI crt_logb(double x) { return ::logb(x); }
static float  TRT_GUEST_ABI crt_logbf(float x) { return ::logbf(x); }
static double TRT_GUEST_ABI crt_nearbyint(double x) { return ::nearbyint(x); }
static float  TRT_GUEST_ABI crt_nearbyintf(float x) { return ::nearbyintf(x); }
static double TRT_GUEST_ABI crt_rint(double x) { return ::rint(x); }
static float  TRT_GUEST_ABI crt_rintf(float x) { return ::rintf(x); }
static i32    TRT_GUEST_ABI crt_lrint(double x) { return (i32)::lrint(x); }
static i32    TRT_GUEST_ABI crt_lrintf(float x) { return (i32)::lrintf(x); }
static i64    TRT_GUEST_ABI crt_llrint(double x) { return (i64)::llrint(x); }
static i64    TRT_GUEST_ABI crt_llrintf(float x) { return (i64)::llrintf(x); }
static i32    TRT_GUEST_ABI crt_lround(double x) { return (i32)::lround(x); }
static i32    TRT_GUEST_ABI crt_lroundf(float x) { return (i32)::lroundf(x); }
static i64    TRT_GUEST_ABI crt_llround(double x) { return (i64)::llround(x); }
static i64    TRT_GUEST_ABI crt_llroundf(float x) { return (i64)::llroundf(x); }
static float  TRT_GUEST_ABI crt_roundf(float x) { return ::roundf(x); }
static float  TRT_GUEST_ABI crt_truncf(float x) { return ::truncf(x); }
static double TRT_GUEST_ABI crt_hypot(double x, double y) { return ::hypot(x, y); }
static float  TRT_GUEST_ABI crt_hypotf(float x, float y) { return ::hypotf(x, y); }
#ifdef _WIN32
static double TRT_GUEST_ABI crt__j0(double x) { return ::_j0(x); }
static double TRT_GUEST_ABI crt__j1(double x) { return ::_j1(x); }
static double TRT_GUEST_ABI crt__jn(i32 n, double x) { return ::_jn(n, x); }
static double TRT_GUEST_ABI crt__y0(double x) { return ::_y0(x); }
static double TRT_GUEST_ABI crt__y1(double x) { return ::_y1(x); }
static double TRT_GUEST_ABI crt__yn(i32 n, double x) { return ::_yn(n, x); }
#else
static double TRT_GUEST_ABI crt__j0(double x) { return ::j0(x); }
static double TRT_GUEST_ABI crt__j1(double x) { return ::j1(x); }
static double TRT_GUEST_ABI crt__jn(i32 n, double x) { return ::jn(n, x); }
static double TRT_GUEST_ABI crt__y0(double x) { return ::y0(x); }
static double TRT_GUEST_ABI crt__y1(double x) { return ::y1(x); }
static double TRT_GUEST_ABI crt__yn(i32 n, double x) { return ::yn(n, x); }
#endif
static double TRT_GUEST_ABI crt__chgsign(double x) { u64 b = 0; memcpy(&b, &x, 8); b ^= (1ull << 63); memcpy(&x, &b, 8); return x; }
static float  TRT_GUEST_ABI crt__chgsignf(float x) { u32 b = 0; memcpy(&b, &x, 4); b ^= (1u << 31); memcpy(&x, &b, 4); return x; }
static i32 TRT_GUEST_ABI crt__isnanf(float x) { return std::isnan(x) ? 1 : 0; }
static i32 TRT_GUEST_ABI crt__finitef(float x) { return std::isfinite(x) ? 1 : 0; }
static i32 TRT_GUEST_ABI crt__fpclassf(float x) {
  u32 bits = 0; memcpy(&bits, &x, 4);
  const bool neg = (bits >> 31) != 0; const u32 exp = (bits >> 23) & 0xFFu; const u32 frac = bits & 0x7FFFFFu;
  if (exp == 0xFFu) return frac == 0 ? (neg ? 0x0004 : 0x0200) : ((frac & 0x400000u) ? 0x0002 : 0x0001);
  if (exp == 0) return frac == 0 ? (neg ? 0x0020 : 0x0040) : (neg ? 0x0010 : 0x0080);
  return neg ? 0x0008 : 0x0100;
}
static i16 TRT_GUEST_ABI crt__dclass(double x) {
  if (std::isnan(x)) return 2; if (std::isinf(x)) return 1; if (x == 0.0) return 0;
  return std::fpclassify(x) == FP_SUBNORMAL ? -2 : -1;
}
static i16 TRT_GUEST_ABI crt__fdclass(float x) {
  if (std::isnan(x)) return 2; if (std::isinf(x)) return 1; if (x == 0.0f) return 0;
  return std::fpclassify(x) == FP_SUBNORMAL ? -2 : -1;
}
static i32 TRT_GUEST_ABI crt__dsign(double x) { return std::signbit(x) ? 1 : 0; }
static i32 TRT_GUEST_ABI crt__fdsign(float x) { return std::signbit(x) ? 1 : 0; }
static i16 TRT_GUEST_ABI crt__dtest(double* px) { return px ? crt__dclass(*px) : 0; }
static i16 TRT_GUEST_ABI crt__fdtest(float* px) { return px ? crt__fdclass(*px) : 0; }
static double TRT_GUEST_ABI crt_nan(const char* tag) { return ::nan(tag ? tag : ""); }
static float  TRT_GUEST_ABI crt_nanf(const char* tag) { return ::nanf(tag ? tag : ""); }

// ---- Lane 3 Part 3: _mb* Multibyte & _l Locale Variants --------------------
static i32 TRT_GUEST_ABI crt__getmbcp(void) { return g_msvcrt_mbcp.load(); }
static i32 TRT_GUEST_ABI crt__setmbcp(i32 cp) {
  if (cp == 0 || cp == -2 || cp == -3 || cp == -4) { g_msvcrt_mbcp.store(cp == 0 ? 0 : 1252); return 0; }
  if (cp > 0) { g_msvcrt_mbcp.store(cp); return 0; }
  set_errno_from_host(EINVAL); return -1;
}
static i32 TRT_GUEST_ABI crt__ismbbtrail(u32) { return 0; }
static i32 TRT_GUEST_ABI crt__ismbcalnum(u32 c) { return (c < 256) ? isalnum((u8)c) : 0; }
static i32 TRT_GUEST_ABI crt__ismbcalpha(u32 c) { return (c < 256) ? isalpha((u8)c) : 0; }
static i32 TRT_GUEST_ABI crt__ismbcdigit(u32 c) { return (c < 256) ? isdigit((u8)c) : 0; }
static i32 TRT_GUEST_ABI crt__ismbcspace(u32 c) { return (c < 256) ? isspace((u8)c) : 0; }
static i32 TRT_GUEST_ABI crt__ismbclower(u32 c) { return (c < 256) ? islower((u8)c) : 0; }
static i32 TRT_GUEST_ABI crt__ismbcupper(u32 c) { return (c < 256) ? isupper((u8)c) : 0; }
static i32 TRT_GUEST_ABI crt__ismbcprint(u32 c) { return (c < 256) ? isprint((u8)c) : 0; }
static i32 TRT_GUEST_ABI crt__ismbcpunct(u32 c) { return (c < 256) ? ispunct((u8)c) : 0; }
static u32 TRT_GUEST_ABI crt__mbctolower(u32 c) { return (c < 256) ? (u32)tolower((u8)c) : c; }
static u32 TRT_GUEST_ABI crt__mbctoupper(u32 c) { return (c < 256) ? (u32)toupper((u8)c) : c; }
static u8* TRT_GUEST_ABI crt__mbschr(const u8* s, u32 c) { return s ? (u8*)strchr((const char*)s, (int)(c & 0xFFu)) : nullptr; }
static u8* TRT_GUEST_ABI crt__mbsrchr(const u8* s, u32 c) { return s ? (u8*)strrchr((const char*)s, (int)(c & 0xFFu)) : nullptr; }
static i32 TRT_GUEST_ABI crt__mbsicmp(const u8* a, const u8* b) { return crt__stricmp((const char*)a, (const char*)b); }
static i32 TRT_GUEST_ABI crt__mbsncmp(const u8* a, const u8* b, u64 n) {
  if (!a || !b) return a ? 1 : (b ? -1 : 0);
  return strncmp((const char*)a, (const char*)b, (size_t)n);
}
static i32 TRT_GUEST_ABI crt__mbsnicmp(const u8* a, const u8* b, u64 n) { return crt__strnicmp((const char*)a, (const char*)b, n); }
static u64 TRT_GUEST_ABI crt__mbslen(const u8* s) { return s ? strlen((const char*)s) : 0; }
static u64 TRT_GUEST_ABI crt__mbsnlen(const u8* s, u64 m) { return s ? strnlen((const char*)s, (size_t)m) : 0; }
static u8* TRT_GUEST_ABI crt__mbscpy(u8* d, const u8* s) { return (d && s) ? (u8*)strcpy((char*)d, (const char*)s) : d; }
static i32 TRT_GUEST_ABI crt__mbscpy_s(u8* d, u64 cap, const u8* s) {
  if (!d || cap == 0 || !s) { if (d && cap) d[0] = 0; set_errno_from_host(EINVAL); return EINVAL; }
  size_t n = strlen((const char*)s);
  if (n + 1 > cap) { d[0] = 0; set_errno_from_host(ERANGE); return ERANGE; }
  memcpy(d, s, n + 1); return 0;
}
static u8* TRT_GUEST_ABI crt__mbsncpy(u8* d, const u8* s, u64 n) { return (d && s) ? (u8*)strncpy((char*)d, (const char*)s, (size_t)n) : d; }
static i32 TRT_GUEST_ABI crt__mbsncpy_s(u8* d, u64 cap, const u8* s, u64 cnt) {
  if (!d || cap == 0 || !s) { if (d && cap) d[0] = 0; set_errno_from_host(EINVAL); return EINVAL; }
  size_t sl = strlen((const char*)s), n = (cnt == (u64)-1) ? sl : (sl < cnt ? sl : (size_t)cnt);
  if (n + 1 > cap) {
    if (cnt == (u64)-1) { memcpy(d, s, cap - 1); d[cap - 1] = 0; return 80; }
    d[0] = 0; set_errno_from_host(ERANGE); return ERANGE;
  }
  memcpy(d, s, n); d[n] = 0; return 0;
}
static u8* TRT_GUEST_ABI crt__mbscat(u8* d, const u8* s) { return (d && s) ? (u8*)strcat((char*)d, (const char*)s) : d; }
static i32 TRT_GUEST_ABI crt__mbscat_s(u8* d, u64 cap, const u8* s) {
  if (!d || cap == 0 || !s) { if (d && cap) d[0] = 0; set_errno_from_host(EINVAL); return EINVAL; }
  size_t dl = strnlen((const char*)d, (size_t)cap), sl = strlen((const char*)s);
  if (dl + sl + 1 > cap) { d[0] = 0; set_errno_from_host(ERANGE); return ERANGE; }
  memcpy(d + dl, s, sl + 1); return 0;
}
static u8* TRT_GUEST_ABI crt__mbsncat(u8* d, const u8* s, u64 n) { return (d && s) ? (u8*)strncat((char*)d, (const char*)s, (size_t)n) : d; }
static i32 TRT_GUEST_ABI crt__mbsncat_s(u8* d, u64 cap, const u8* s, u64 cnt) {
  if (!d || cap == 0 || !s) { if (d && cap) d[0] = 0; set_errno_from_host(EINVAL); return EINVAL; }
  size_t dl = strnlen((const char*)d, (size_t)cap), sl = strlen((const char*)s);
  size_t n = (cnt == (u64)-1) ? sl : (sl < cnt ? sl : (size_t)cnt);
  if (dl + n + 1 > cap) { d[0] = 0; set_errno_from_host(ERANGE); return ERANGE; }
  memcpy(d + dl, s, n); d[dl + n] = 0; return 0;
}
static u8* TRT_GUEST_ABI crt__mbsinc(const u8* s) { return s ? (u8*)(s + 1) : nullptr; }
static u8* TRT_GUEST_ABI crt__mbsdec(const u8* a, const u8* c) { return (a && c && c > a) ? (u8*)(c - 1) : nullptr; }
static u32 TRT_GUEST_ABI crt__mbsnextc(const u8* s) { return s ? (u32)*s : 0; }
static u8* TRT_GUEST_ABI crt__mbsninc(const u8* s, u64 n) { if (!s) return nullptr; for (u64 i = 0; i < n && *s; ++i) ++s; return (u8*)s; }
static u64 TRT_GUEST_ABI crt__mbsnbcnt(const u8* s, u64 n) { if (!s) return 0; u64 i = 0; while (i < n && s[i]) ++i; return i; }
static u64 TRT_GUEST_ABI crt__mbsnccnt(const u8* s, u64 n) { return crt__mbsnbcnt(s, n); }
static u8* TRT_GUEST_ABI crt__mbspbrk(const u8* s, const u8* t) { return (s && t) ? (u8*)strpbrk((const char*)s, (const char*)t) : nullptr; }
static u64 TRT_GUEST_ABI crt__mbsspn(const u8* s, const u8* t) { return (s && t) ? strspn((const char*)s, (const char*)t) : 0; }
static u64 TRT_GUEST_ABI crt__mbscspn(const u8* s, const u8* t) { return (s && t) ? strcspn((const char*)s, (const char*)t) : 0; }
static u8* TRT_GUEST_ABI crt__mbstok_s(u8* str, const u8* delim, u8** ctx) {
  if (!delim || !ctx) { set_errno_from_host(EINVAL); return nullptr; }
  u8* p = str ? str : *ctx; if (!p) return nullptr;
  p += strspn((const char*)p, (const char*)delim);
  if (!*p) { *ctx = nullptr; return nullptr; }
  u8* tok = p; p += strcspn((const char*)p, (const char*)delim);
  if (*p) { *p = 0; *ctx = p + 1; } else { *ctx = nullptr; }
  return tok;
}
static u8* TRT_GUEST_ABI crt__mbstok(u8* str, const u8* delim) {
  static thread_local u8* t_ctx = nullptr; return crt__mbstok_s(str, delim, &t_ctx);
}
static u8* TRT_GUEST_ABI crt__mbslwr(u8* s) { return (u8*)crt__strlwr((char*)s); }
static i32 TRT_GUEST_ABI crt__mbslwr_s(u8* s, u64 cap) {
  if (!s || cap == 0) { set_errno_from_host(EINVAL); return EINVAL; }
  for (u64 i = 0; i < cap && s[i]; ++i) s[i] = (u8)tolower(s[i]);
  return 0;
}
static u8* TRT_GUEST_ABI crt__mbsupr(u8* s) { if (!s) return nullptr; for (u8* p = s; *p; ++p) *p = (u8)toupper(*p); return s; }
static i32 TRT_GUEST_ABI crt__mbsupr_s(u8* s, u64 cap) {
  if (!s || cap == 0) { set_errno_from_host(EINVAL); return EINVAL; }
  for (u64 i = 0; i < cap && s[i]; ++i) s[i] = (u8)toupper(s[i]);
  return 0;
}

// ---- _l Locale Variants ----------------------------------------------------
static i32 TRT_GUEST_ABI crt__stricmp_l(const char* a, const char* b, void*) { return crt__stricmp(a, b); }
static i32 TRT_GUEST_ABI crt__strnicmp_l(const char* a, const char* b, u64 n, void*) { return crt__strnicmp(a, b, n); }
static i32 TRT_GUEST_ABI crt__strcoll_l(const char* a, const char* b, void*) { return crt_strcoll(a, b); }
static i32 TRT_GUEST_ABI crt__stricoll_l(const char* a, const char* b, void*) { return crt__stricmp(a, b); }
static i32 TRT_GUEST_ABI crt__strncoll_l(const char* a, const char* b, u64 n, void*) { return strncmp(a ? a : "", b ? b : "", (size_t)n); }
static i32 TRT_GUEST_ABI crt__strnicoll_l(const char* a, const char* b, u64 n, void*) { return crt__strnicmp(a, b, n); }
static u64 TRT_GUEST_ABI crt__strxfrm_l(char* d, const char* s, u64 n, void*) { return crt_strxfrm(d, s, n); }
static char* TRT_GUEST_ABI crt__strlwr_l(char* s, void*) { return crt__strlwr(s); }
static char* TRT_GUEST_ABI crt__strupr_l(char* s, void*) { return (char*)crt__mbsupr((u8*)s); }
static i32 TRT_GUEST_ABI crt__strlwr_s_l(char* s, u64 c, void*) { return crt__mbslwr_s((u8*)s, c); }
static i32 TRT_GUEST_ABI crt__strupr_s_l(char* s, u64 c, void*) { return crt__mbsupr_s((u8*)s, c); }
static double TRT_GUEST_ABI crt__strtod_l(const char* s, char** e, void*) { return crt_s4_strtod(s, e); }
static float  TRT_GUEST_ABI crt__strtof_l(const char* s, char** e, void*) { return s ? strtof(s, e) : 0.0f; }
static i64    TRT_GUEST_ABI crt__strtol_l(const char* s, char** e, i32 b, void*) { return crt_strtol(s, e, b); }
static u32    TRT_GUEST_ABI crt__strtoul_l(const char* s, char** e, i32 b, void*) { return crt_strtoul(s, e, b); }
static i64    TRT_GUEST_ABI crt__strtoi64_l(const char* s, char** e, i32 b, void*) { return crt__strtoi64(s, e, b); }
static u64    TRT_GUEST_ABI crt__strtoui64_l(const char* s, char** e, i32 b, void*) { return crt__strtoui64(s, e, b); }
static i32    TRT_GUEST_ABI crt__atoi_l(const char* s, void*) { return crt_atoi(s); }
static i32    TRT_GUEST_ABI crt__atol_l(const char* s, void*) { return crt_atol(s); }
static double TRT_GUEST_ABI crt__atof_l(const char* s, void*) { return crt_atof(s); }
static i64    TRT_GUEST_ABI crt__atoi64_l(const char* s, void*) { return s ? (i64)strtoll(s, nullptr, 10) : 0; }
static i32 TRT_GUEST_ABI crt__wcsicmp_l(const u16* a, const u16* b, void*) { return crt__wcsicmp(a, b); }
static i32 TRT_GUEST_ABI crt__wcsnicmp_l(const u16* a, const u16* b, u64 n, void*) { return crt__wcsnicmp(a, b, n); }
static i32 TRT_GUEST_ABI crt__wcscoll_l(const u16* a, const u16* b, void*) { return crt_wcscoll(a, b); }
static i32 TRT_GUEST_ABI crt__wcsicoll_l(const u16* a, const u16* b, void*) { return crt__wcsicmp(a, b); }
static i32 TRT_GUEST_ABI crt__wcsncoll_l(const u16* a, const u16* b, u64 n, void*) {
  if (!a || !b) return a ? 1 : (b ? -1 : 0);
  for (u64 i = 0; i < n; ++i) { if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1; if (!a[i]) break; }
  return 0;
}
static i32 TRT_GUEST_ABI crt__wcsnicoll_l(const u16* a, const u16* b, u64 n, void*) { return crt__wcsnicmp(a, b, n); }
static u64 TRT_GUEST_ABI crt__wcsxfrm_l(u16* d, const u16* s, u64 n, void*) { return crt_wcsxfrm(d, s, n); }
static u16* TRT_GUEST_ABI crt__wcslwr_l(u16* s, void*) { return crt__wcslwr(s); }
static u16* TRT_GUEST_ABI crt__wcsupr_l(u16* s, void*) { if (!s) return nullptr; for (u16* p = s; *p; ++p) *p = crt_towupper(*p); return s; }
static i32 TRT_GUEST_ABI crt__wcslwr_s_l(u16* s, u64 c, void*) { if (!s || !c) { set_errno_from_host(EINVAL); return EINVAL; } for (u64 i = 0; i < c && s[i]; ++i) s[i] = crt_towlower(s[i]); return 0; }
static i32 TRT_GUEST_ABI crt__wcsupr_s_l(u16* s, u64 c, void*) { if (!s || !c) { set_errno_from_host(EINVAL); return EINVAL; } for (u64 i = 0; i < c && s[i]; ++i) s[i] = crt_towupper(s[i]); return 0; }
static double TRT_GUEST_ABI crt__wcstod_l(const u16* s, u16** endp, void*) {
  if (!s) { if (endp) *endp = nullptr; return 0.0; }
  char t[128]; size_t n = 0; while (n + 1 < sizeof(t) && s[n] && s[n] < 128) { t[n] = (char)s[n]; ++n; } t[n] = 0;
  char* e8 = nullptr; double v = strtod(t, &e8);
  if (endp) *endp = (u16*)(s + (e8 ? (size_t)(e8 - t) : 0));
  return v;
}
static float TRT_GUEST_ABI crt__wcstof_l(const u16* s, u16** e, void*) { return (float)crt__wcstod_l(s, e, nullptr); }
static i64 TRT_GUEST_ABI crt__wcstol_l(const u16* s, u16** e, i32 b, void*) { return crt_wcstol(s, e, b); }
static u64 TRT_GUEST_ABI crt__wcstoul_l(const u16* s, u16** e, i32 b, void*) { return crt_wcstoul(s, e, b); }
static i64 TRT_GUEST_ABI crt__wcstoi64_l(const u16* s, u16** e, i32 b, void*) { return crt__wcstoi64(s, e, b); }
static u64 TRT_GUEST_ABI crt__wcstoui64_l(const u16* s, u16** e, i32 b, void*) { return crt__wcstoui64(s, e, b); }
static i32 TRT_GUEST_ABI crt__wtoi_l(const u16* s, void*) { return (i32)crt_wcstol(s, nullptr, 10); }
static i32 TRT_GUEST_ABI crt__wtol_l(const u16* s, void*) { return (i32)crt_wcstol(s, nullptr, 10); }
static double TRT_GUEST_ABI crt__wtof_l(const u16* s, void*) { return crt__wcstod_l(s, nullptr, nullptr); }
static i64 TRT_GUEST_ABI crt__wtoi64_l(const u16* s, void*) { return crt__wcstoi64(s, nullptr, 10); }
static i32 TRT_GUEST_ABI crt__isalnum_l(i32 c, void*) { return crt_isalnum(c); }
static i32 TRT_GUEST_ABI crt__isalpha_l(i32 c, void*) { return crt_isalpha(c); }
static i32 TRT_GUEST_ABI crt__isdigit_l(i32 c, void*) { return crt_isdigit(c); }
static i32 TRT_GUEST_ABI crt__isxdigit_l(i32 c, void*) { return crt_isxdigit(c); }
static i32 TRT_GUEST_ABI crt__isspace_l(i32 c, void*) { return crt_isspace(c); }
static i32 TRT_GUEST_ABI crt__islower_l(i32 c, void*) { return crt_islower(c); }
static i32 TRT_GUEST_ABI crt__isupper_l(i32 c, void*) { return crt_isupper(c); }
static i32 TRT_GUEST_ABI crt__isprint_l(i32 c, void*) { return crt_isprint(c); }
static i32 TRT_GUEST_ABI crt__ispunct_l(i32 c, void*) { return crt_ispunct(c); }
static i32 TRT_GUEST_ABI crt__iscntrl_l(i32 c, void*) { return crt_iscntrl(c); }
static i32 TRT_GUEST_ABI crt__isgraph_l(i32 c, void*) { return crt_isgraph(c); }
static i32 TRT_GUEST_ABI crt__tolower_l(i32 c, void*) { return crt_tolower(c); }
static i32 TRT_GUEST_ABI crt__toupper_l(i32 c, void*) { return crt_toupper(c); }
static i32 TRT_GUEST_ABI crt__iswalnum_l(u16 c, void*) { return crt_iswalnum(c); }
static i32 TRT_GUEST_ABI crt__iswalpha_l(u16 c, void*) { return crt_iswalpha(c); }
static i32 TRT_GUEST_ABI crt__iswdigit_l(u16 c, void*) { return crt_iswdigit(c); }
static i32 TRT_GUEST_ABI crt__iswxdigit_l(u16 c, void*) { return crt_iswxdigit(c); }
static i32 TRT_GUEST_ABI crt__iswspace_l(u16 c, void*) { return crt_iswspace(c); }
static i32 TRT_GUEST_ABI crt__iswlower_l(u16 c, void*) { return crt_iswlower(c); }
static i32 TRT_GUEST_ABI crt__iswupper_l(u16 c, void*) { return crt_iswupper(c); }
static i32 TRT_GUEST_ABI crt__iswprint_l(u16 c, void*) { return crt_iswprint(c); }
static i32 TRT_GUEST_ABI crt__iswpunct_l(u16 c, void*) { return crt_iswpunct(c); }
static i32 TRT_GUEST_ABI crt__iswcntrl_l(u16 c, void*) { return (c < 128) ? iscntrl((u8)c) : 0; }
static i32 TRT_GUEST_ABI crt__iswgraph_l(u16 c, void*) { return (c < 128) ? isgraph((u8)c) : 0; }
static u16 TRT_GUEST_ABI crt__towlower_l(u16 c, void*) { return crt_towlower(c); }
static u16 TRT_GUEST_ABI crt__towupper_l(u16 c, void*) { return crt_towupper(c); }
static u64 TRT_GUEST_ABI crt__mbstowcs_l(u16* d, const char* s, u64 n, void*) { return crt_mbstowcs(d, s, n); }
static i32 TRT_GUEST_ABI crt__mbstowcs_s_l(u64* ret, u16* d, u64 cap, const char* s, u64 cnt, void*) {
  if (!s || (d && !cap)) { set_errno_from_host(EINVAL); return EINVAL; }
  size_t sl = strlen(s), tc = (cnt == (u64)-1) ? sl : (sl < cnt ? sl : (size_t)cnt);
  if (!d) { if (ret) *ret = sl + 1; return 0; }
  if (tc + 1 > cap) {
    if (cnt == (u64)-1) { for (size_t i = 0; i + 1 < cap; ++i) d[i] = (u16)(u8)s[i]; d[cap - 1] = 0; if (ret) *ret = cap; return 80; }
    d[0] = 0; set_errno_from_host(ERANGE); return ERANGE;
  }
  for (size_t i = 0; i < tc; ++i) d[i] = (u16)(u8)s[i];
  d[tc] = 0; if (ret) *ret = tc + 1; return 0;
}
static u64 TRT_GUEST_ABI crt__wcstombs_l(char* d, const u16* s, u64 n, void*) { return crt_wcstombs(d, s, n); }
static i32 TRT_GUEST_ABI crt__wcstombs_s_l(u64* ret, char* d, u64 cap, const u16* s, u64 cnt, void*) {
  if (!s || (d && !cap)) { set_errno_from_host(EINVAL); return EINVAL; }
  size_t sl = 0; while (s[sl]) ++sl;
  size_t tc = (cnt == (u64)-1) ? sl : (sl < cnt ? sl : (size_t)cnt);
  if (!d) { if (ret) *ret = sl + 1; return 0; }
  if (tc + 1 > cap) {
    if (cnt == (u64)-1) { for (size_t i = 0; i + 1 < cap; ++i) d[i] = (char)(s[i] & 0xFFu); d[cap - 1] = 0; if (ret) *ret = cap; return 80; }
    d[0] = 0; set_errno_from_host(ERANGE); return ERANGE;
  }
  for (size_t i = 0; i < tc; ++i) d[i] = (char)(s[i] & 0xFFu);
  d[tc] = 0; if (ret) *ret = tc + 1; return 0;
}
static i32 TRT_GUEST_ABI crt__mbtowc_l(u16* wc, const char* s, u64 n, void*) { return crt_mbtowc(wc, s, n); }
static i32 TRT_GUEST_ABI crt__wctomb_l(char* s, u16 wc, void*) { return crt_wctomb(s, wc); }
static i32 TRT_GUEST_ABI crt__wctomb_s_l(i32* ret, char* s, u64 cap, u16 wc, void*) {
  if (!s) { if (ret) *ret = 0; return 0; }
  if (cap < 1) { set_errno_from_host(ERANGE); return ERANGE; }
  s[0] = (char)(wc & 0xFFu); if (ret) *ret = 1; return 0;
}



// Lane 3: msvcrt!_lseek (32-bit offset) shares the 64-bit seek core.
static i32 TRT_GUEST_ABI crt_msvcrt_lseek(i32 fd, i32 offset, i32 origin) {
  return static_cast<i32>(crt__lseeki64(fd, offset, origin));
}
const trt_named_fn k_msvcrt_fns[] = {
    // CRT globals (data pointers)
    {"abs", (void*)&crt_abs},
    {"labs", (void*)&crt_labs},
    {"_ftol", (void*)&crt__ftol},
    {"_filelength", (void*)&crt__filelength},
    {"_setmode", (void*)&crt__setmode},
    {"_localtime64", (void*)&crt__localtime64},
    {"__sys_nerr", (void*)&crt___sys_nerr},
    {"_encoded_null", (void*)&crt__encoded_null},
    {"__p__fmode", (void*)&crt___p__fmode},
    {"__p__commode", (void*)&crt___p__commode},
    {"__p___initenv", (void*)&crt___p___initenv},
    {"__p__environ", (void*)&crt___p__environ},
    {"__p___argv", (void*)&crt___p___argv},
    {"__p__acmdln", (void*)&crt___p__acmdln},
    {"__p___argc", (void*)&crt___p___argc},
    {"__p__timezone", (void*)&crt___p__timezone},
    {"__p__tzname", (void*)&crt___p__tzname},
    {"__dllonexit", (void*)&crt___dllonexit},
    {"_open", (void*)&crt__open},
    {"fgetc", (void*)&crt_fgetc},
    {"_adjust_fdiv", (void*)&g_msvcrt_adjust_fdiv},    {"_filbuf", (void*)&crt__filbuf},
    {"_flsbuf", (void*)&crt__flsbuf},
    {"_isctype", (void*)&crt__isctype},
    {"_stricoll", (void*)&crt__stricoll},
    {"_pctype", (void*)&g_pctype_ptr},

    {"_environ", (void*)&g_msvcrt_environ},
    {"__CppXcptFilter", (void*)&crt___CppXcptFilter},
    {"__C_specific_handler", (void*)&trt_crt_C_specific_handler},
    {"??1type_info@@UAE@XZ", (void*)&crt__type_info_dtor},
    {"?_type_info_dtor_internal_method@type_info@@QEAAXXZ", (void*)&crt__type_info_dtor},
    {"__initenv",          (void*)&g_msvcrt_initenv},
    {"_commode",           (void*)&g_msvcrt_commode},
    {"_fmode",             (void*)&g_msvcrt_fmode},
    {"_timezone",          (void*)&g_msvcrt_timezone},
    {"_daylight",          (void*)&g_msvcrt_daylight},
    {"__p__daylight",      (void*)&crt___p__daylight},
    {"_acmdln",            (void*)&g_msvcrt_acmdln},
    {"__lconv_init",       (void*)&crt___lconv_init},
    {"_pclose",            (void*)&crt__pclose},
    {"_wpopen",            (void*)&crt__wpopen},
    {"_popen",             (void*)&crt__popen},
    {"gmtime",             (void*)&crt__gmtime64},
    {"localtime",          (void*)&crt__localtime64},
    {"mktime",             (void*)&crt_mktime},
    {"_mktime64",          (void*)&crt_mktime},
    {"time",               (void*)&crt__time64},
    {"strtod",             (void*)&crt_s4_strtod},
    {"_fpclass",           (void*)&crt__fpclass},
    {"_tzname",            (void*)g_msvcrt_tzname},
    // Startup, locks, threads, signals, setjmp
    {"___lc_codepage_func",(void*)&crt___lc_codepage_func},
    {"___mb_cur_max_func", (void*)&crt___mb_cur_max_func},
    {"__iob_func",         (void*)&crt___iob_func},
    {"__getmainargs",      (void*)&crt___getmainargs},
    {"__set_app_type",     (void*)&crt___set_app_type},
    {"__setusermatherr",   (void*)&crt___setusermatherr},
    {"_initterm",          (void*)&crt__initterm},
    {"_initterm_e",        (void*)&crt__initterm_e},
    {"_errno",             (void*)&crt__errno},
    {"_lock",              (void*)&crt_lock},
    {"_unlock",            (void*)&crt_unlock},
    {"_getpid",            (void*)&crt__getpid},
    {"_set_error_mode",    (void*)&crt__set_error_mode},
    {"_getmaxstdio",       (void*)&crt__getmaxstdio},
    {"_setmaxstdio",       (void*)&crt__setmaxstdio},
    {"_beginthreadex",     (void*)&crt__beginthreadex},
    {"_endthreadex",       (void*)&crt__endthreadex},
    {"atexit",             (void*)&crt_atexit},
    {"_cexit",             (void*)&crt__cexit},
    {"_c_exit",            (void*)&crt__c_exit},
    {"exit",               (void*)&crt_exit},
    {"_exit",              (void*)&crt__exit},
    {"_Exit",              (void*)&crt__Exit},
    {"quick_exit",         (void*)&crt_quick_exit},
    {"abort",              (void*)&crt_abort},
    {"_amsg_exit",         (void*)&crt__amsg_exit},
    {"_assert",            (void*)&crt__assert},
    {"signal",             (void*)&crt_signal},
    {"raise",              (void*)&crt_raise},
    {"_setjmp",            (void*)&crt__setjmp},
    {"longjmp",            (void*)&crt_longjmp},
    // x87 compiler helpers + operator new/delete (Undertale, GameMaker
    // PE32, telemetry 2026-12-08): the PE32 trap already handles these
    // at call time, but the static import scan only consults this table,
    // so they bound as NAMED GAPs. _setjmp3 aliases the Win64 _setjmp
    // (same 2-arg shape); operator new/delete alias the CRT heap.
    {"_CIexp",             (void*)&crt__CIexp},
    {"_CIlog",             (void*)&crt__CIlog},
    {"_CIatan",            (void*)&crt__CIatan},
    {"_CIcos",             (void*)&crt__CIcos},
    {"_CIasin",            (void*)&crt__CIasin},
    {"_CIsin",             (void*)&crt__CIsin},
    {"_CIatan2",           (void*)&crt__CIatan2},
    {"_CIacos",            (void*)&crt__CIacos},
    {"_CIfmod",            (void*)&crt__CIfmod},
    {"_CIsqrt",            (void*)&crt__CIsqrt},
    {"_CIpow",             (void*)&crt__CIpow},
    {"_setjmp3",           (void*)&crt__setjmp},
    {"??2@YAPAXI@Z",      (void*)&crt_malloc},
    {"??3@YAXPAX@Z",      (void*)&crt_free},
    // Heap
    {"malloc",             (void*)&crt_malloc},
    {"calloc",             (void*)&crt_calloc},
    {"realloc",            (void*)&crt_realloc},
    {"free",               (void*)&crt_free},
    {"_aligned_malloc",    (void*)&crt__aligned_malloc},
    {"_aligned_free",      (void*)&crt__aligned_free},
    // Run 422: os-fallback imports (GHWT_Definitive). _fstati64 is the
    // VS2005 name for _fstat32i64 (64-bit size, 32-bit times); fopen_s had
    // no msvcrt.dll registration (only _wfopen_s did).
    {"_aligned_realloc",   (void*)&crt__aligned_realloc},
    {"_fstati64",          (void*)&crt__fstat32i64},
    {"fopen_s",            (void*)&crt_fopen_s},
    // Mem / String / Ctype
    {"memcpy",             (void*)&crt_memcpy},
    {"memmove",            (void*)&crt_memmove},
    {"memset",             (void*)&crt_memset},
    {"memcmp",             (void*)&crt_memcmp},
    {"memchr",             (void*)&crt_memchr},
    {"_memicmp",           (void*)&crt__memicmp},
    {"strlen",             (void*)&crt_strlen},
    {"strcmp",             (void*)&crt_strcmp},
    {"strncmp",            (void*)&crt_strncmp},
    {"strcoll",            (void*)&crt_strcoll},
    {"strxfrm",            (void*)&crt_strxfrm},
    {"_stricmp",           (void*)&crt__stricmp},
    {"_strcmpi",           (void*)&crt__stricmp},
    {"strcpy",             (void*)&crt_strcpy},
    {"strcpy_s",           (void*)&crt_strcpy_s},
    {"strncpy_s",          (void*)&crt_strncpy_s},
    {"strncpy",            (void*)&crt_strncpy},
    {"strcat",             (void*)&crt_strcat},
    {"strcat_s",           (void*)&crt_strcat_s},
    {"strncat",            (void*)&crt_strncat},
    {"strchr",             (void*)&crt_strchr},
    {"strrchr",            (void*)&crt_strrchr},
    {"strstr",             (void*)&crt_strstr},
    {"strpbrk",            (void*)&crt_strpbrk},
    {"strcspn",            (void*)&crt_strcspn},
    {"strspn",             (void*)&crt_strspn},
    {"_strdup",            (void*)&crt__strdup},
    {"strerror",           (void*)&crt_strerror},
    {"strtol",             (void*)&crt_strtol},
    {"strtoul",            (void*)&crt_strtoul},
    {"_strtoi64",          (void*)&crt__strtoi64},
    {"_strtoui64",         (void*)&crt__strtoui64},
    {"atoi",               (void*)&crt_atoi},
    {"atof",               (void*)&crt_atof},
    {"_itoa_s",            (void*)&crt__itoa_s},
    {"_ultoa",             (void*)&crt__ultoa},
    {"wcslen",             (void*)&crt_wcslen},
    {"wcscmp",             (void*)&crt_wcscmp},
    {"wcscoll",            (void*)&crt_wcscoll},
    {"wcsxfrm",            (void*)&crt_wcsxfrm},
    {"wcscpy",             (void*)&crt_wcscpy},
    {"wcscpy_s",           (void*)&crt_wcscpy_s},
    {"wcstol",             (void*)&crt_wcstol},
    {"mbstowcs",           (void*)&crt_mbstowcs},
    {"wcstombs",           (void*)&crt_wcstombs},
    {"isalnum",            (void*)&crt_isalnum},
    {"isalpha",            (void*)&crt_isalpha},
    {"isdigit",            (void*)&crt_isdigit},
    {"isspace",            (void*)&crt_isspace},
    {"isxdigit",           (void*)&crt_isxdigit},
    {"tolower",            (void*)&crt_tolower},
    {"toupper",            (void*)&crt_toupper},
    {"towlower",           (void*)&crt_towlower},
    {"towupper",           (void*)&crt_towupper},
    {"iswctype",           (void*)&crt_iswctype},
    // Locale / Time / Env
    {"localeconv",         (void*)&crt_localeconv},
    {"setlocale",          (void*)&crt_setlocale},
    {"_time64",            (void*)&crt__time64},
    {"_gmtime64",          (void*)&crt__gmtime64},
    {"_tzset",             (void*)&crt__tzset},
    {"clock",              (void*)&crt_clock},
    {"strftime",           (void*)&crt_strftime},
    {"wcsftime",           (void*)&crt_wcsftime},
    {"getenv",             (void*)&crt_getenv},
    {"_putenv_s",          (void*)&crt__putenv_s},
    {"_wgetenv",           (void*)&crt__wgetenv},
    {"_wputenv",           (void*)&crt__wputenv},
    {"_wputenv_s",         (void*)&crt__wputenv_s},
    // Math / Sort / Rand
    {"acos",               (void*)&crt_acos},
    {"asin",               (void*)&crt_asin},
    {"atan",               (void*)&crt_atan},
    {"ceil",               (void*)&crt_ceil},
    {"cosh",               (void*)&crt_cosh},
    {"log10",              (void*)&crt_log10},
    {"sinh",               (void*)&crt_sinh},
    {"tan",                (void*)&crt_tan},
    {"tanh",               (void*)&crt_tanh},
    {"_hypot",             (void*)&crt__hypot},
    {"_nextafter",         (void*)&crt__nextafter},
    {"srand",              (void*)&crt_srand},
    {"rand",               (void*)&crt_rand},
    {"rand_s",             (void*)&crt_rand_s},
    {"qsort",              (void*)&crt_qsort},
    {"bsearch",            (void*)&crt_bsearch},
    // File / FD / Dir / Printf
    {"fopen",              (void*)&crt_fopen},
    {"_wfopen",            (void*)&crt__wfopen},
    {"_wfopen_s",          (void*)&crt__wfopen_s},
    {"_wfsopen",           (void*)&crt__wfsopen},
    {"freopen_s",          (void*)&crt_freopen_s},
    {"fclose",             (void*)&crt_fclose},
    {"fread",              (void*)&crt_fread},
    {"fwrite",             (void*)&crt_fwrite},
    {"fflush",             (void*)&crt_fflush},
    {"feof",               (void*)&crt_feof},
    {"ferror",             (void*)&crt_ferror},
    {"fseek",              (void*)&crt_fseek},
    {"ftell",              (void*)&crt_ftell},
    {"rewind",             (void*)&crt_rewind},
    {"fgetpos",            (void*)&crt_fgetpos},
    {"fsetpos",            (void*)&crt_fsetpos},
    {"_fseeki64",          (void*)&crt__fseeki64},
    {"_ftelli64",          (void*)&crt__ftelli64},
    {"fgets",              (void*)&crt_fgets},
    {"getc",               (void*)&crt_getc},
    {"ungetc",             (void*)&crt_ungetc},
    {"fputc",              (void*)&crt_fputc},
    {"putc",               (void*)&crt_putc},
    {"putchar",            (void*)&crt_putchar},
    {"fputs",              (void*)&crt_fputs},
    {"puts",               (void*)&crt_puts},
    {"getwc",              (void*)&crt_getwc},
    {"fputwc",             (void*)&crt_fputwc},
    {"putwc",              (void*)&crt_putwc},
    {"ungetwc",            (void*)&crt_ungetwc},
    {"setbuf",             (void*)&crt_setbuf},
    {"setvbuf",            (void*)&crt_setvbuf},
    {"remove",             (void*)&crt_remove},
    {"perror",             (void*)&crt_perror},
    {"_fileno",            (void*)&crt__fileno},
    {"_fdopen",            (void*)&crt__fdopen},
    {"_close",             (void*)&crt__close},
    {"_dup",               (void*)&crt__dup},
    {"_read",              (void*)&crt__read},
    {"_write",             (void*)&crt__write},
    {"_lseeki64",          (void*)&crt__lseeki64},
    {"_lseek",             (void*)&crt_msvcrt_lseek},
    {"_telli64",           (void*)&crt__telli64},
    {"_filelengthi64",     (void*)&crt__filelengthi64},
    {"_chsize",            (void*)&crt__chsize},
    {"_fstat",             (void*)&crt__fstat},
    {"_fstat64",           (void*)&crt__fstat64},
    {"_open_osfhandle",    (void*)&crt__open_osfhandle},
    {"_get_osfhandle",     (void*)&crt__get_osfhandle},
    {"_wchdir",            (void*)&crt__wchdir},
    {"_chdir",             (void*)&crt__chdir},
    {"_wgetcwd",           (void*)&crt__wgetcwd},
    {"_getcwd",            (void*)&crt__getcwd},
    {"_findfirst",         (void*)&crt__findfirst64i32},
    {"_findnext",          (void*)&crt__findnext64i32},
    {"_wfindfirst",        (void*)&crt__wfindfirst64i32},
    {"_wfindnext",         (void*)&crt__wfindnext64i32},
    {"_findfirst64",       (void*)&crt__findfirst64},
    {"_findnext64",        (void*)&crt__findnext64},
    {"_wfindfirst64",      (void*)&crt__wfindfirst64},
    {"_wfindnext64",       (void*)&crt__wfindnext64},
    {"_findfirst64i32",    (void*)&crt__findfirst64i32},
    {"_findnext64i32",     (void*)&crt__findnext64i32},
    {"_wfindfirst64i32",   (void*)&crt__wfindfirst64i32},
    {"_wfindnext64i32",    (void*)&crt__wfindnext64i32},
    {"_findfirst32",       (void*)&crt__findfirst32},
    {"_findnext32",        (void*)&crt__findnext32},
    {"_wfindfirst32",      (void*)&crt__wfindfirst32},
    {"_wfindnext32",       (void*)&crt__wfindnext32},
    {"_findfirst32i64",    (void*)&crt__findfirst32i64},
    {"_findnext32i64",     (void*)&crt__findnext32i64},
    {"_wfindfirst32i64",   (void*)&crt__wfindfirst32i64},
    {"_wfindnext32i64",    (void*)&crt__wfindnext32i64},
    {"_findclose",         (void*)&crt__findclose},
    {"_vsnprintf",         (void*)&crt__vsnprintf_real},
    {"_vsnprintf_s",       (void*)&crt__vsnprintf_s},
    {"_vscprintf",         (void*)&crt__vscprintf},
    {"vsnprintf",          (void*)&crt_vsnprintf_alias},
    {"snprintf",           (void*)&crt_snprintf},
    {"_snprintf",          (void*)&crt__snprintf},
    {"_snprintf_s",        (void*)&crt__snprintf_s},
    {"vsprintf",           (void*)&crt_vsprintf},
    {"vsprintf_s",         (void*)&crt_vsprintf_s},
    {"sprintf",            (void*)&crt_sprintf},
    {"sprintf_s",          (void*)&crt_sprintf_s},
    {"_vsnwprintf",        (void*)&crt__vsnwprintf},
    {"_vsnwprintf_s",      (void*)&crt__vsnwprintf_s},
    {"vswprintf",          (void*)&crt_vswprintf},
    {"_vscwprintf",        (void*)&crt__vscwprintf},
    {"_snwprintf",         (void*)&crt__snwprintf},
    {"_snwprintf_s",       (void*)&crt__snwprintf_s},
    {"swprintf",           (void*)&crt_swprintf},
    {"swprintf_s",         (void*)&crt_swprintf_s},
    {"sscanf",             (void*)&crt_sscanf},
    {"sscanf_s",           (void*)&crt_sscanf_s},
    {"vfprintf",           (void*)&crt_vfprintf},
    {"printf",             (void*)&crt_s3_printf},
    {"wprintf",            (void*)&crt_s3_wprintf},
    {"fprintf",            (void*)&crt_fprintf},
    {"fwprintf",           (void*)&crt_fwprintf},
    // Math
    {"sin",                (void*)&crt_sin},
    {"cos",                (void*)&crt_cos},
    {"sqrt",               (void*)&crt_sqrt},
    {"pow",                (void*)&crt_pow},
    {"floor",              (void*)&crt_floor},
    {"fmod",               (void*)&crt_fmod},
    {"atan2",              (void*)&crt_atan2},
    {"fabs",               (void*)&crt_fabs},
    {"exp",                (void*)&crt_exp},
    {"log",                (void*)&crt_log},
    {"log2",               (void*)&crt_log2},
    {"trunc",              (void*)&crt_trunc},
    {"round",              (void*)&crt_round},
    {"ldexp",              (void*)&crt_ldexp},
    {"frexp",              (void*)&crt_frexp},
    {"modf",               (void*)&crt_modf},
    {"sinf",               (void*)&crt_sinf},
    {"cosf",               (void*)&crt_cosf},
    {"sqrtf",              (void*)&crt_sqrtf},
    {"powf",               (void*)&crt_powf},
    {"floorf",             (void*)&crt_floorf},
    {"fmodf",              (void*)&crt_fmodf},
    {"atan2f",             (void*)&crt_atan2f},
    {"fabsf",              (void*)&crt_fabsf},
    {"expf",               (void*)&crt_expf},
    {"logf",               (void*)&crt_logf},
    {"_isnan",             (void*)&crt__isnan},
    {"_finite",            (void*)&crt__finite},
    {"_copysign",          (void*)&crt__copysign},
    // Extra strings & ctype
    {"wcscat",             (void*)&crt_wcscat},
    {"wcsncat",            (void*)&crt_wcsncat},
    {"wcsncpy",            (void*)&crt_wcsncpy},
    {"wcsncmp",            (void*)&crt_wcsncmp},
    {"wcschr",             (void*)&crt_wcschr},
    {"wcsrchr",            (void*)&crt_wcsrchr},
    {"wcsstr",             (void*)&crt_wcsstr},
    {"_wcsicmp",           (void*)&crt__wcsicmp},
    {"_wcsnicmp",          (void*)&crt__wcsnicmp},
    {"_strnicmp",          (void*)&crt__strnicmp},
    {"_strlwr",            (void*)&crt__strlwr},
    {"_wcslwr",            (void*)&crt__wcslwr},
    {"_wcsdup",            (void*)&crt__wcsdup},
    {"wcstoul",            (void*)&crt_wcstoul},
    {"_wcstoi64",          (void*)&crt__wcstoi64},
    {"_wcstoui64",         (void*)&crt__wcstoui64},
    {"islower",            (void*)&crt_islower},
    {"isupper",            (void*)&crt_isupper},
    {"ispunct",            (void*)&crt_ispunct},
    {"iscntrl",            (void*)&crt_iscntrl},
    {"isprint",            (void*)&crt_isprint},
    {"isgraph",            (void*)&crt_isgraph},
    {"iswdigit",           (void*)&crt_iswdigit},
    {"iswalpha",           (void*)&crt_iswalpha},
    {"iswspace",           (void*)&crt_iswspace},
    {"iswalnum",           (void*)&crt_iswalnum},
    {"iswupper",           (void*)&crt_iswupper},
    {"iswlower",           (void*)&crt_iswlower},
    // FS / Stat / Rename
    {"_access",            (void*)&crt__access},
    {"_waccess",           (void*)&crt__waccess},
    {"_stat",              (void*)&crt__stat},
    {"_stat64",            (void*)&crt__stat64},
    {"_stat64i32",         (void*)&crt__stat64i32},
    {"_wstat",             (void*)&crt__wstat},
    {"_wstat64",           (void*)&crt__wstat64},
    {"_wstat64i32",        (void*)&crt__wstat64i32},
    {"_unlink",            (void*)&crt__unlink},
    {"_wunlink",           (void*)&crt__wunlink},
    {"_mkdir",             (void*)&crt__mkdir},
    {"_wmkdir",            (void*)&crt__wmkdir},
    {"_rmdir",             (void*)&crt__rmdir},
    {"_wrmdir",            (void*)&crt__wrmdir},
    {"rename",             (void*)&crt_rename},
    {"_wrename",           (void*)&crt__wrename},
    {"_chmod",             (void*)&crt__chmod},
    {"_wchmod",            (void*)&crt__wchmod},
    // Run 96 Outlast: MSVCR100-on-msvcrt surface (see crt_terminate block).
    {"??2@YAPEAX_K@Z",     (void*)&crt_malloc},
    {"??3@YAXPEAX@Z",      (void*)&crt_free},
    {"??_U@YAPEAX_K@Z",    (void*)&crt_malloc},
    {"??_V@YAXPEAX@Z",     (void*)&crt_free},
    {"?terminate@@YAXXZ",  (void*)&crt_terminate},
    {"?unexpected@@YAXXZ", (void*)&crt_unexpected},
    {"??0exception@@QEAA@AEBQEBDH@Z", (void*)&crt_exception64_ctor_msg},
    {"??0exception@@QEAA@AEBV0@@Z",    (void*)&crt_exception64_ctor_copy},
    {"??1exception@@UEAA@XZ",          (void*)&crt_exception64_dtor},
    {"?what@exception@@UEBAPEBDXZ",    (void*)&crt_exception64_what},
    {"??1type_info@@UEAA@XZ",          (void*)&crt__type_info_dtor},
    {"_iob",               (void*)g_files},
    {"__pioinfo",          (void*)g_pioinfo},
    {"__badioinfo",        (void*)&g_badioinfo},
    {"__mb_cur_max",       (void*)&g_mb_cur_max},
    {"__winitenv",         (void*)&g_msvcrt_winitenv},
    {"_wenviron",          (void*)&g_msvcrt_wenviron},
    {"_clearfp",           (void*)&crt__clearfp},
    {"_fpreset",           (void*)&crt__fpreset},
    {"_strrev",            (void*)&crt__strrev},
    {"_statusfp",          (void*)&crt__statusfp},
    {"_controlfp",         (void*)&crt__controlfp},
    {"_control87",         (void*)&crt__controlfp},
    {"_controlfp_s",       (void*)&crt__controlfp_s},
    {"_configthreadlocale", (void*)&crt__configthreadlocale},
    {"_invoke_watson",     (void*)&crt__invoke_watson},
    {"_XcptFilter",        (void*)&crt__XcptFilter},
    {"__CxxFrameHandler",  (void*)&trt_CxxFrameHandler3},
    {"_CxxThrowException", (void*)&crt_cxx_throw_msvcrt},
    {"_purecall",          (void*)&crt_purecall_msvcrt},
    {"_onexit",            (void*)&crt__onexit},
    {"_set_new_handler",   (void*)&crt__set_new_handler},
    {"_callnewh",          (void*)&crt__callnewh},
    {"__unDName",          (void*)&crt___unDName},
    {"_isatty",            (void*)&crt__isatty},
    {"_itoa",              (void*)&crt__itoa},
    {"_ltoa",              (void*)&crt__ltoa},
    {"atol",               (void*)&crt_atol},
    {"isleadbyte",         (void*)&crt_isleadbyte},
    {"_ismbblead",         (void*)&crt__ismbblead},
    {"iswpunct",           (void*)&crt_iswpunct},
    {"iswprint",           (void*)&crt_iswprint},
    {"iswxdigit",          (void*)&crt_iswxdigit},
    {"wctomb",             (void*)&crt_wctomb},
    {"mbtowc",             (void*)&crt_mbtowc},
    {"_mbscmp",            (void*)&crt__mbscmp},
    {"modff",              (void*)&crt_modff},
    {"acosf",              (void*)&crt_acosf},
    {"asinf",              (void*)&crt_asinf},
    {"ceilf",              (void*)&crt_ceilf},
    {"ctime",              (void*)&crt_ctime},
    {"_wctime",            (void*)&crt__wctime},
    {"_strtime",           (void*)&crt__strtime},
    {"_strdate",           (void*)&crt__strdate},
    {"_tempnam",           (void*)&crt__tempnam},
    {"_wfullpath",         (void*)&crt__wfullpath},
    {"_fullpath",          (void*)&crt__fullpath},
    {"_wsopen",            (void*)&crt__wsopen},
    {"_sopen",             (void*)&crt__sopen},
    {"__wgetmainargs",     (void*)&crt___wgetmainargs},

    // Lane 3: Wine POSIX-to-MSIX CRT exports
    {"_wopen", (void*)&crt__wopen},
    {"_sopen_s", (void*)&crt__sopen_s},
    {"_wsopen_s", (void*)&crt__wsopen_s},
    {"_creat", (void*)&crt__creat},
    {"_wcreat", (void*)&crt__wcreat},
    {"_tell", (void*)&crt__tell},
    {"_eof", (void*)&crt__eof},
    {"_commit", (void*)&crt__commit},
    {"_chsize_s", (void*)&crt__chsize_s},
    {"_locking", (void*)&crt__locking},
    {"_dup2", (void*)&crt__dup2},
    {"_pipe", (void*)&crt__pipe},
    {"_umask", (void*)&crt__umask},
    {"_umask_s", (void*)&crt__umask_s},
    {"_stat32", (void*)&crt__stat},
    {"_stat32i64", (void*)&crt__stat32i64},
    {"_wstat32", (void*)&crt__wstat},
    {"_wstat32i64", (void*)&crt__wstat32i64},
    {"_fstat32", (void*)&crt__fstat},
    {"_fstat64i32", (void*)&crt__fstat64i32},
    {"_fstat32i64", (void*)&crt__fstat32i64},
    {"_utime", (void*)&crt__utime64},
    {"_utime32", (void*)&crt__utime32},
    {"_utime64", (void*)&crt__utime64},
    {"_wutime", (void*)&crt__wutime64},
    {"_wutime32", (void*)&crt__wutime32},
    {"_wutime64", (void*)&crt__wutime64},
    {"_futime", (void*)&crt__futime64},
    {"_futime32", (void*)&crt__futime32},
    {"_futime64", (void*)&crt__futime64},
    {"_access_s", (void*)&crt__access_s},
    {"_waccess_s", (void*)&crt__waccess_s},
    {"_getdrive", (void*)&crt__getdrive},
    {"_chdrive", (void*)&crt__chdrive},
    {"_getdrives", (void*)&crt__getdrives},
    {"_getdcwd", (void*)&crt__getdcwd},
    {"_wgetdcwd", (void*)&crt__wgetdcwd},
    {"_splitpath", (void*)&crt__splitpath},
    {"_splitpath_s", (void*)&crt__splitpath_s},
    {"_wsplitpath_s", (void*)&crt__wsplitpath_s},
    {"_makepath", (void*)&crt__makepath},
    {"_wmakepath", (void*)&crt__wmakepath},
    {"_wmakepath_s", (void*)&crt__wmakepath_s},
    {"_mktemp", (void*)&crt__mktemp},
    {"_wmktemp", (void*)&crt__wmktemp},
    {"_mktemp_s", (void*)&crt__mktemp_s},
    {"_wmktemp_s", (void*)&crt__wmktemp_s},
    {"_wtempnam", (void*)&crt__wtempnam},
    {"unlink", (void*)&crt__unlink},
    {"_wremove", (void*)&crt__wunlink},
    {"_time32", (void*)&crt__time32},
    {"difftime", (void*)&crt_difftime},
    {"_difftime32", (void*)&crt__difftime32},
    {"_difftime64", (void*)&crt_difftime},
    {"_localtime32", (void*)&crt__localtime32},
    {"_localtime32_s", (void*)&crt__localtime32_s},
    {"_localtime64_s", (void*)&crt__localtime64_s},
    {"_gmtime32", (void*)&crt__gmtime32},
    {"_gmtime32_s", (void*)&crt__gmtime32_s},
    {"_gmtime64_s", (void*)&crt__gmtime64_s},
    {"_mktime32", (void*)&crt__mktime32},
    {"_mkgmtime", (void*)&crt__mkgmtime64},
    {"_mkgmtime32", (void*)&crt__mkgmtime32},
    {"_mkgmtime64", (void*)&crt__mkgmtime64},
    {"_ctime32", (void*)&crt__ctime32},
    {"_ctime64", (void*)&crt_ctime},
    {"_ctime32_s", (void*)&crt__ctime32_s},
    {"_ctime64_s", (void*)&crt__ctime64_s},
    {"_wctime32", (void*)&crt__wctime32},
    {"_wctime64", (void*)&crt__wctime},
    {"_wctime32_s", (void*)&crt__wctime32_s},
    {"_wctime64_s", (void*)&crt__wctime64_s},
    {"asctime_s", (void*)&crt_asctime_s},
    {"_wasctime", (void*)&crt__wasctime},
    {"_wasctime_s", (void*)&crt__wasctime_s},
    {"_ftime", (void*)&crt__ftime64},
    {"_ftime32", (void*)&crt__ftime32},
    {"_ftime64", (void*)&crt__ftime64},
    {"_ftime32_s", (void*)&crt__ftime32_s},
    {"_ftime64_s", (void*)&crt__ftime64_s},
    {"_get_timezone", (void*)&crt__get_timezone},
    {"_get_daylight", (void*)&crt__get_daylight},
    {"_get_dstbias", (void*)&crt__get_dstbias},
    {"_get_tzname", (void*)&crt__get_tzname},
    {"timespec_get", (void*)&crt__timespec64_get},
    {"_timespec32_get", (void*)&crt__timespec32_get},
    {"_timespec64_get", (void*)&crt__timespec64_get},
    {"_strftime_l", (void*)&crt__strftime_l},
    {"_wcsftime_l", (void*)&crt__wcsftime_l},
    {"cbrt", (void*)&crt_cbrt},
    {"cbrtf", (void*)&crt_cbrtf},
    {"cbrtl", (void*)&crt_cbrt},
    {"expm1", (void*)&crt_expm1},
    {"expm1f", (void*)&crt_expm1f},
    {"log1p", (void*)&crt_log1p},
    {"log1pf", (void*)&crt_log1pf},
    {"log2f", (void*)&crt_log2f},
    {"acosh", (void*)&crt_acosh},
    {"acoshf", (void*)&crt_acoshf},
    {"asinh", (void*)&crt_asinh},
    {"asinhf", (void*)&crt_asinhf},
    {"atanh", (void*)&crt_atanh},
    {"atanhf", (void*)&crt_atanhf},
    {"erf", (void*)&crt_erf},
    {"erff", (void*)&crt_erff},
    {"erfc", (void*)&crt_erfc},
    {"erfcf", (void*)&crt_erfcf},
    {"tgamma", (void*)&crt_tgamma},
    {"tgammaf", (void*)&crt_tgammaf},
    {"lgamma", (void*)&crt_lgamma},
    {"lgammaf", (void*)&crt_lgammaf},
    {"fma", (void*)&crt_fma},
    {"fmaf", (void*)&crt_fmaf},
    {"fmax", (void*)&crt_fmax},
    {"fmaxf", (void*)&crt_fmaxf},
    {"fmin", (void*)&crt_fmin},
    {"fminf", (void*)&crt_fminf},
    {"fdim", (void*)&crt_fdim},
    {"fdimf", (void*)&crt_fdimf},
    {"remquo", (void*)&crt_remquo},
    {"remquof", (void*)&crt_remquof},
    {"remainder", (void*)&crt_remainder},
    {"remainderf", (void*)&crt_remainderf},
    {"nextafter", (void*)&crt_nextafter},
    {"nextafterf", (void*)&crt_nextafterf},
    {"_nextafterf", (void*)&crt_nextafterf},
    {"copysign", (void*)&crt_copysign},
    {"copysignf", (void*)&crt_copysignf},
    {"_copysignf", (void*)&crt_copysignf},
    {"scalbn", (void*)&crt_scalbn},
    {"scalbnf", (void*)&crt_scalbnf},
    {"scalbln", (void*)&crt_scalbln},
    {"scalblnf", (void*)&crt_scalblnf},
    {"ilogb", (void*)&crt_ilogb},
    {"ilogbf", (void*)&crt_ilogbf},
    {"logb", (void*)&crt_logb},
    {"logbf", (void*)&crt_logbf},
    {"_logb", (void*)&crt_logb},
    {"_logbf", (void*)&crt_logbf},
    {"nearbyint", (void*)&crt_nearbyint},
    {"nearbyintf", (void*)&crt_nearbyintf},
    {"rint", (void*)&crt_rint},
    {"rintf", (void*)&crt_rintf},
    {"lrint", (void*)&crt_lrint},
    {"lrintf", (void*)&crt_lrintf},
    {"llrint", (void*)&crt_llrint},
    {"llrintf", (void*)&crt_llrintf},
    {"lround", (void*)&crt_lround},
    {"lroundf", (void*)&crt_lroundf},
    {"llround", (void*)&crt_llround},
    {"llroundf", (void*)&crt_llroundf},
    {"roundf", (void*)&crt_roundf},
    {"truncf", (void*)&crt_truncf},
    {"hypot", (void*)&crt_hypot},
    {"hypotf", (void*)&crt_hypotf},
    {"_hypotf", (void*)&crt_hypotf},
    {"_j0", (void*)&crt__j0},
    {"_j1", (void*)&crt__j1},
    {"_jn", (void*)&crt__jn},
    {"_y0", (void*)&crt__y0},
    {"_y1", (void*)&crt__y1},
    {"_yn", (void*)&crt__yn},
    {"_chgsign", (void*)&crt__chgsign},
    {"_chgsignf", (void*)&crt__chgsignf},
    {"_isnanf", (void*)&crt__isnanf},
    {"_finitef", (void*)&crt__finitef},
    {"_fpclassf", (void*)&crt__fpclassf},
    {"_dclass", (void*)&crt__dclass},
    {"_fdclass", (void*)&crt__fdclass},
    {"_dsign", (void*)&crt__dsign},
    {"_fdsign", (void*)&crt__fdsign},
    {"_dtest", (void*)&crt__dtest},
    {"_fdtest", (void*)&crt__fdtest},
    {"nan", (void*)&crt_nan},
    {"nanf", (void*)&crt_nanf},
    {"_getmbcp", (void*)&crt__getmbcp},
    {"_setmbcp", (void*)&crt__setmbcp},
    {"_ismbbtrail", (void*)&crt__ismbbtrail},
    {"_ismbcalnum", (void*)&crt__ismbcalnum},
    {"_ismbcalpha", (void*)&crt__ismbcalpha},
    {"_ismbcdigit", (void*)&crt__ismbcdigit},
    {"_ismbcspace", (void*)&crt__ismbcspace},
    {"_ismbclower", (void*)&crt__ismbclower},
    {"_ismbcupper", (void*)&crt__ismbcupper},
    {"_ismbcprint", (void*)&crt__ismbcprint},
    {"_ismbcpunct", (void*)&crt__ismbcpunct},
    {"_mbctolower", (void*)&crt__mbctolower},
    {"_mbctoupper", (void*)&crt__mbctoupper},
    {"_mbschr", (void*)&crt__mbschr},
    {"_mbsrchr", (void*)&crt__mbsrchr},
    {"_mbsicmp", (void*)&crt__mbsicmp},
    {"_mbsncmp", (void*)&crt__mbsncmp},
    {"_mbsnicmp", (void*)&crt__mbsnicmp},
    {"_mbslen", (void*)&crt__mbslen},
    {"_mbsnlen", (void*)&crt__mbsnlen},
    {"_mbscpy", (void*)&crt__mbscpy},
    {"_mbscpy_s", (void*)&crt__mbscpy_s},
    {"_mbsncpy", (void*)&crt__mbsncpy},
    {"_mbsncpy_s", (void*)&crt__mbsncpy_s},
    {"_mbscat", (void*)&crt__mbscat},
    {"_mbscat_s", (void*)&crt__mbscat_s},
    {"_mbsncat", (void*)&crt__mbsncat},
    {"_mbsncat_s", (void*)&crt__mbsncat_s},
    {"_mbsinc", (void*)&crt__mbsinc},
    {"_mbsdec", (void*)&crt__mbsdec},
    {"_mbsnextc", (void*)&crt__mbsnextc},
    {"_mbsninc", (void*)&crt__mbsninc},
    {"_mbsnbcnt", (void*)&crt__mbsnbcnt},
    {"_mbsnccnt", (void*)&crt__mbsnccnt},
    {"_mbspbrk", (void*)&crt__mbspbrk},
    {"_mbsspn", (void*)&crt__mbsspn},
    {"_mbscspn", (void*)&crt__mbscspn},
    {"_mbstok", (void*)&crt__mbstok},
    {"_mbstok_s", (void*)&crt__mbstok_s},
    {"_mbslwr", (void*)&crt__mbslwr},
    {"_mbslwr_s", (void*)&crt__mbslwr_s},
    {"_mbsupr", (void*)&crt__mbsupr},
    {"_mbsupr_s", (void*)&crt__mbsupr_s},
    {"_stricmp_l", (void*)&crt__stricmp_l},
    {"_strnicmp_l", (void*)&crt__strnicmp_l},
    {"_strcoll_l", (void*)&crt__strcoll_l},
    {"_stricoll_l", (void*)&crt__stricoll_l},
    {"_strncoll_l", (void*)&crt__strncoll_l},
    {"_strnicoll_l", (void*)&crt__strnicoll_l},
    {"_strxfrm_l", (void*)&crt__strxfrm_l},
    {"_strlwr_l", (void*)&crt__strlwr_l},
    {"_strupr_l", (void*)&crt__strupr_l},
    {"_strlwr_s_l", (void*)&crt__strlwr_s_l},
    {"_strupr_s_l", (void*)&crt__strupr_s_l},
    {"_strtod_l", (void*)&crt__strtod_l},
    {"_strtof_l", (void*)&crt__strtof_l},
    {"_strtol_l", (void*)&crt__strtol_l},
    {"_strtoul_l", (void*)&crt__strtoul_l},
    {"_strtoi64_l", (void*)&crt__strtoi64_l},
    {"_strtoui64_l", (void*)&crt__strtoui64_l},
    {"_atoi_l", (void*)&crt__atoi_l},
    {"_atol_l", (void*)&crt__atol_l},
    {"_atof_l", (void*)&crt__atof_l},
    {"_atoi64_l", (void*)&crt__atoi64_l},
    {"_wcsicmp_l", (void*)&crt__wcsicmp_l},
    {"_wcsnicmp_l", (void*)&crt__wcsnicmp_l},
    {"_wcscoll_l", (void*)&crt__wcscoll_l},
    {"_wcsicoll_l", (void*)&crt__wcsicoll_l},
    {"_wcsncoll_l", (void*)&crt__wcsncoll_l},
    {"_wcsnicoll_l", (void*)&crt__wcsnicoll_l},
    {"_wcsxfrm_l", (void*)&crt__wcsxfrm_l},
    {"_wcslwr_l", (void*)&crt__wcslwr_l},
    {"_wcsupr_l", (void*)&crt__wcsupr_l},
    {"_wcslwr_s_l", (void*)&crt__wcslwr_s_l},
    {"_wcsupr_s_l", (void*)&crt__wcsupr_s_l},
    {"_wcstod_l", (void*)&crt__wcstod_l},
    {"_wcstof_l", (void*)&crt__wcstof_l},
    {"_wcstol_l", (void*)&crt__wcstol_l},
    {"_wcstoul_l", (void*)&crt__wcstoul_l},
    {"_wcstoi64_l", (void*)&crt__wcstoi64_l},
    {"_wcstoui64_l", (void*)&crt__wcstoui64_l},
    {"_wtoi_l", (void*)&crt__wtoi_l},
    {"_wtol_l", (void*)&crt__wtol_l},
    {"_wtof_l", (void*)&crt__wtof_l},
    {"_wtoi64_l", (void*)&crt__wtoi64_l},
    {"_isalnum_l", (void*)&crt__isalnum_l},
    {"_isalpha_l", (void*)&crt__isalpha_l},
    {"_isdigit_l", (void*)&crt__isdigit_l},
    {"_isxdigit_l", (void*)&crt__isxdigit_l},
    {"_isspace_l", (void*)&crt__isspace_l},
    {"_islower_l", (void*)&crt__islower_l},
    {"_isupper_l", (void*)&crt__isupper_l},
    {"_isprint_l", (void*)&crt__isprint_l},
    {"_ispunct_l", (void*)&crt__ispunct_l},
    {"_iscntrl_l", (void*)&crt__iscntrl_l},
    {"_isgraph_l", (void*)&crt__isgraph_l},
    {"_tolower_l", (void*)&crt__tolower_l},
    {"_toupper_l", (void*)&crt__toupper_l},
    {"_iswalnum_l", (void*)&crt__iswalnum_l},
    {"_iswalpha_l", (void*)&crt__iswalpha_l},
    {"_iswdigit_l", (void*)&crt__iswdigit_l},
    {"_iswxdigit_l", (void*)&crt__iswxdigit_l},
    {"_iswspace_l", (void*)&crt__iswspace_l},
    {"_iswlower_l", (void*)&crt__iswlower_l},
    {"_iswupper_l", (void*)&crt__iswupper_l},
    {"_iswprint_l", (void*)&crt__iswprint_l},
    {"_iswpunct_l", (void*)&crt__iswpunct_l},
    {"_iswcntrl_l", (void*)&crt__iswcntrl_l},
    {"_iswgraph_l", (void*)&crt__iswgraph_l},
    {"_towlower_l", (void*)&crt__towlower_l},
    {"_towupper_l", (void*)&crt__towupper_l},
    {"_mbstowcs_l", (void*)&crt__mbstowcs_l},
    {"_mbstowcs_s_l", (void*)&crt__mbstowcs_s_l},
    {"_wcstombs_l", (void*)&crt__wcstombs_l},
    {"_wcstombs_s_l", (void*)&crt__wcstombs_s_l},
    {"_mbtowc_l", (void*)&crt__mbtowc_l},
    {"_wctomb_l", (void*)&crt__wctomb_l},
    {"_wctomb_s_l", (void*)&crt__wctomb_s_l},
};

}  // namespace

extern "C" void trt_set_ucrt_open_osfhandle(void* fn);
// ---- VC10 / VCRuntime tails (telemetry 2026-12-06) -----------------------
// Slay the Spire's jvm.dll binds msvcr100's C++ surface: operator delete is
// the allocator family (freed with crt_free), terminate() goes through the
// abort path, and the RTTI-name cache cleaner + debugger hook are no-ops
// by design. VCRuntime gains the purecall/unexpected handler slots (real
// store-and-return-previous semantics) and __intrinsic_setjmp, which is
// crt__setjmp under its intrinsic name (same (env, frame) signature).
static void TRT_GUEST_ABI crt_vc10_terminate(void) {
  trt_core_log("msvcr100: terminate() invoked");
  crt_abort();
}

static void TRT_GUEST_ABI crt__wassert(const u16* expr, const u16* file,
                                       u32 line) {
  char e[128], f[128];
  u32 i = 0;
  if (expr)
    for (; i < 127 && expr[i]; ++i) e[i] = (char)(expr[i] & 0x7F);
  e[i] = 0;
  i = 0;
  if (file)
    for (; i < 127 && file[i]; ++i) f[i] = (char)(file[i] & 0x7F);
  f[i] = 0;
  crt__assert(e, f, line);
}

static void TRT_GUEST_ABI crt_noop_ptr(const void*) {}
static void TRT_GUEST_ABI crt_debugger_hook(i32) {}

static void* g_purecall_handler = nullptr;
static void* g_unexpected_handler = nullptr;
static void* TRT_GUEST_ABI crt_set_purecall_handler(void* h) {
  void* prev = g_purecall_handler;
  g_purecall_handler = h;
  return prev;
}
static void* TRT_GUEST_ABI crt_set_unexpected_handler(void* h) {
  void* prev = g_unexpected_handler;
  g_unexpected_handler = h;
  return prev;
}

// Forward: defined below the registration tables (after k_vc10_fns).
static int TRT_GUEST_ABI crt__purecall(void);
static void TRT_GUEST_ABI crt__CxxThrowException(void* obj, const void* info);

// Sweep #2 real CRT helpers for msvcr80.dll (Worms Crazy Golf) and msvcr120.dll (POSTAL 2).
static i32 TRT_GUEST_ABI crt_memmove_s(void* dst, u64 dstsz, const void* src, u64 count) {
  if (count == 0) return 0;
  if (!dst || !src) return 22;  // EINVAL
  if (count > dstsz) return 34; // ERANGE
  memmove(dst, src, static_cast<size_t>(count));
  return 0;
}

static char* TRT_GUEST_ABI crt_asctime(const struct tm* tm_ptr) {
  static thread_local char buf[32];
  if (!tm_ptr) return nullptr;
  static const char* const k_wday[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  static const char* const k_mon[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  const int wd = (tm_ptr->tm_wday >= 0 && tm_ptr->tm_wday < 7) ? tm_ptr->tm_wday : 0;
  const int mo = (tm_ptr->tm_mon >= 0 && tm_ptr->tm_mon < 12) ? tm_ptr->tm_mon : 0;
  snprintf(buf, sizeof(buf), "%.3s %.3s%3d %02d:%02d:%02d %d\n",
           k_wday[wd], k_mon[mo], tm_ptr->tm_mday,
           tm_ptr->tm_hour, tm_ptr->tm_min, tm_ptr->tm_sec,
           1900 + tm_ptr->tm_year);
  return buf;
}

static constexpr uintptr_t k_crt_ptr_cookie = static_cast<uintptr_t>(0x5A5A3C3C96966969ULL);
static void* TRT_GUEST_ABI crt__encode_pointer(void* p) {
  return reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(p) ^ k_crt_ptr_cookie);
}
static void* TRT_GUEST_ABI crt__decode_pointer(void* p) {
  return reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(p) ^ k_crt_ptr_cookie);
}
static i32 TRT_GUEST_ABI crt__heapchk(void) {
  return -2;  // _HEAPOK
}
static u64 TRT_GUEST_ABI crt__beginthread(void* start, u32 stack_size, void* arg) {
  return crt__beginthreadex(nullptr, stack_size, start, arg, 0, nullptr);
}
static i32 TRT_GUEST_ABI crt__except_handler3(void* rec, void* frame, void* ctx, void* disp) {
  (void)rec; (void)frame; (void)ctx; (void)disp;
  return 1;  // ExceptionContinueSearch
}
static u16 TRT_GUEST_ABI crt___crtGetShowWindowMode(void) {
  return 1;  // SW_SHOWNORMAL
}
// __crtSetUnhandledExceptionFilter stores the CRT's last-chance filter in the
// SAME slot kernel32!SetUnhandledExceptionFilter uses (g_unhandled_filter in
// bridge_kernel32.cpp), so the terminal fatal path consults it. The CRT export
// returns void; the Win32 setter returns the previous filter, which we drop.
extern "C" void* TRT_STDCALL trt_SetUnhandledExceptionFilter(void* filter);
static void TRT_GUEST_ABI crt___crtSetUnhandledExceptionFilter(void* filter) {
  (void)trt_SetUnhandledExceptionFilter(filter);
}
static void* TRT_GUEST_ABI crt__set_se_translator(void* new_fn) {
  static thread_local void* s_se_translator = nullptr;
  void* prev = s_se_translator;
  s_se_translator = new_fn;
  return prev;
}

// Sweep #3 real CRT helpers for msvcr70/71/80/90/100/110/120 (Call of Juarez Gunslinger,
// Poker Night 2, POSTAL 2, Worms Crazy Golf, Hotline Miami, Charlie.Murder, gd_data).
static i32 TRT_GUEST_ABI crt_s3_printf(const char* fmt, ...) {
  if (!fmt) return -1;
  char buf[1024];
  ms_va_list ap;
  ms_va_start(ap, fmt);
  int n = format_ms_vsnprintf(buf, sizeof(buf), fmt, &ap);
  ms_va_end(ap);
  if (n < 0) return n;
  void* out = static_cast<void*>(&g_files[1]);
  if (n < (int)sizeof(buf)) {
    crt_fwrite(buf, 1, (u64)n, out);
  } else {
    std::unique_ptr<char[]> big(new (std::nothrow) char[(size_t)n + 1]);
    if (!big) return -1;
    ms_va_list ap2;
    ms_va_start(ap2, fmt);
    format_ms_vsnprintf(big.get(), (size_t)n + 1, fmt, &ap2);
    ms_va_end(ap2);
    crt_fwrite(big.get(), 1, (u64)n, out);
  }
  return n;
}
static i32 TRT_GUEST_ABI crt_s3_wprintf(const u16* wfmt, ...) {
  if (!wfmt) return -1;
  u16 wbuf[512];
  ms_va_list ap;
  ms_va_start(ap, wfmt);
  int n = format_ms_ws_impl(wbuf, sizeof(wbuf) / sizeof(wbuf[0]), wfmt,
                            [&]() -> u64 { return ms_va_arg(ap, u64); });
  ms_va_end(ap);
  char f8[512];
  u16_to_ascii(wbuf, f8, sizeof(f8));
  trt_core_log(f8);
  return n;
}
static double TRT_GUEST_ABI crt_s3_strtod(const char* s, char** endp) {
  if (!s) {
    if (endp) *endp = nullptr;
    return 0.0;
  }
  return strtod(s, endp);
}
static i32 TRT_GUEST_ABI crt_s3_wtoi(const u16* s) {
  if (!s) return 0;
  char tmp[64];
  size_t i = 0;
  while (s[i] && i + 1 < sizeof(tmp) && s[i] < 0x80u) {
    tmp[i] = static_cast<char>(s[i]);
    ++i;
  }
  tmp[i] = '\0';
  return static_cast<i32>(strtol(tmp, nullptr, 10));
}
static i64 TRT_GUEST_ABI crt_s3_wtoll(const u16* s) {
  if (!s) return 0;
  char tmp[64];
  size_t i = 0;
  while (s[i] && i + 1 < sizeof(tmp) && s[i] < 0x80u) {
    tmp[i] = static_cast<char>(s[i]);
    ++i;
  }
  tmp[i] = '\0';
  return static_cast<i64>(strtoll(tmp, nullptr, 10));
}
static i64 TRT_GUEST_ABI crt_s3_atoi64(const char* s) {
  return s ? static_cast<i64>(strtoll(s, nullptr, 10)) : 0;
}
static char* TRT_GUEST_ABI crt_s3_strupr(char* s) {
  if (!s) return nullptr;
  for (char* p = s; *p; ++p) {
    if (*p >= 'a' && *p <= 'z') *p = static_cast<char>(*p - ('a' - 'A'));
  }
  return s;
}
static i32 TRT_GUEST_ABI crt_s3_strupr_s(char* s, u64 sz) {
  if (!s || sz == 0) return 22;
  for (u64 i = 0; i < sz; ++i) {
    if (s[i] == '\0') return 0;
    if (s[i] >= 'a' && s[i] <= 'z') s[i] = static_cast<char>(s[i] - ('a' - 'A'));
  }
  s[0] = '\0';
  return 22;
}
static u16* TRT_GUEST_ABI crt_s3_wcsupr(u16* s) {
  if (!s) return nullptr;
  for (u16* p = s; *p; ++p) {
    if (*p >= 'a' && *p <= 'z') *p = static_cast<u16>(*p - ('a' - 'A'));
  }
  return s;
}
static i32 TRT_GUEST_ABI crt_s3_wcsupr_s(u16* s, u64 sz) {
  if (!s || sz == 0) return 22;
  for (u64 i = 0; i < sz; ++i) {
    if (s[i] == 0) return 0;
    if (s[i] >= 'a' && s[i] <= 'z') s[i] = static_cast<u16>(s[i] - ('a' - 'A'));
  }
  s[0] = 0;
  return 22;
}
static i32 TRT_GUEST_ABI crt_s3_wcslwr_s(u16* s, u64 sz) {
  if (!s || sz == 0) return 22;
  for (u64 i = 0; i < sz; ++i) {
    if (s[i] == 0) return 0;
    if (s[i] >= 'A' && s[i] <= 'Z') s[i] = static_cast<u16>(s[i] + ('a' - 'A'));
  }
  s[0] = 0;
  return 22;
}
static char* crt_s3_u64toa_impl(u64 val, char* buf, int radix, bool neg) {
  static const char k_dig[] = "0123456789abcdefghijklmnopqrstuvwxyz";
  if (!buf || radix < 2 || radix > 36) return buf;
  char tmp[68];
  size_t n = 0;
  do {
    tmp[n++] = k_dig[val % static_cast<u64>(radix)];
    val /= static_cast<u64>(radix);
  } while (val && n < sizeof(tmp) - 2);
  size_t out = 0;
  if (neg) buf[out++] = '-';
  while (n) buf[out++] = tmp[--n];
  buf[out] = '\0';
  return buf;
}
static char* TRT_GUEST_ABI crt_s3_i64toa(i64 val, char* buf, int radix) {
  if (radix == 10 && val < 0) {
    return crt_s3_u64toa_impl(static_cast<u64>(-(val + 1)) + 1u, buf, radix, true);
  }
  return crt_s3_u64toa_impl(static_cast<u64>(val), buf, radix, false);
}
static char* TRT_GUEST_ABI crt_s3_ui64toa(u64 val, char* buf, int radix) {
  return crt_s3_u64toa_impl(val, buf, radix, false);
}
static u16* TRT_GUEST_ABI crt_s3_itow(i32 val, u16* buf, int radix) {
  if (!buf) return nullptr;
  char tmp[40];
  if (radix == 10 && val < 0) {
    crt_s3_u64toa_impl(static_cast<u64>(-static_cast<i64>(val)), tmp, radix, true);
  } else {
    crt_s3_u64toa_impl(static_cast<u32>(val), tmp, radix, false);
  }
  size_t i = 0;
  for (; tmp[i]; ++i) buf[i] = static_cast<u8>(tmp[i]);
  buf[i] = 0;
  return buf;
}
static i32 TRT_GUEST_ABI crt_s3_itow_s(i32 val, u16* buf, u64 sz, int radix) {
  if (!buf || sz == 0 || radix < 2 || radix > 36) return 22;
  char tmp[40];
  if (radix == 10 && val < 0) {
    crt_s3_u64toa_impl(static_cast<u64>(-static_cast<i64>(val)), tmp, radix, true);
  } else {
    crt_s3_u64toa_impl(static_cast<u32>(val), tmp, radix, false);
  }
  size_t len = strlen(tmp);
  if (len + 1 > sz) { buf[0] = 0; return 34; }
  for (size_t i = 0; i <= len; ++i) buf[i] = static_cast<u8>(tmp[i]);
  return 0;
}
static u16* TRT_GUEST_ABI crt_s3_ultow(u32 val, u16* buf, int radix) {
  if (!buf) return nullptr;
  char tmp[40];
  crt_s3_u64toa_impl(val, tmp, radix, false);
  size_t i = 0;
  for (; tmp[i]; ++i) buf[i] = static_cast<u8>(tmp[i]);
  buf[i] = 0;
  return buf;
}
static void TRT_GUEST_ABI crt_s3_wsplitpath(const u16* path, u16* drive, u16* dir, u16* fname, u16* ext) {
  if (drive) drive[0] = 0;
  if (dir) dir[0] = 0;
  if (fname) fname[0] = 0;
  if (ext) ext[0] = 0;
  if (!path) return;
  size_t p = 0;
  if (path[0] && path[1] == ':') {
    if (drive) { drive[0] = path[0]; drive[1] = ':'; drive[2] = 0; }
    p = 2;
  }
  size_t len = p;
  while (path[len]) ++len;
  size_t slash = p;
  bool has_slash = false;
  for (size_t i = p; i < len; ++i) {
    if (path[i] == '\\' || path[i] == '/') { slash = i + 1; has_slash = true; }
  }
  if (dir && has_slash) {
    size_t dlen = slash - p;
    memcpy(dir, path + p, dlen * sizeof(u16));
    dir[dlen] = 0;
  }
  size_t name_start = has_slash ? slash : p;
  size_t dot = len;
  for (size_t i = len; i > name_start; --i) {
    if (path[i - 1] == '.') { dot = i - 1; break; }
  }
  if (fname) {
    size_t flen = dot - name_start;
    memcpy(fname, path + name_start, flen * sizeof(u16));
    fname[flen] = 0;
  }
  if (ext && dot < len) {
    size_t elen = len - dot;
    memcpy(ext, path + dot, elen * sizeof(u16));
    ext[elen] = 0;
  }
}
static i32 TRT_GUEST_ABI crt_s3_makepath_s(char* out, u64 out_sz, const char* drive,
    const char* dir, const char* fname, const char* ext) {
  if (!out || out_sz == 0) return 22;
  out[0] = '\0';
  size_t pos = 0;
  auto append = [&](const char* s) -> bool {
    if (!s || !*s) return true;
    size_t n = strlen(s);
    if (pos + n >= out_sz) return false;
    memcpy(out + pos, s, n);
    pos += n;
    out[pos] = '\0';
    return true;
  };
  if (drive && drive[0]) {
    if (pos + 2 >= out_sz) { out[0] = '\0'; return 34; }
    out[pos++] = drive[0];
    out[pos++] = ':';
    out[pos] = '\0';
  }
  if (dir && dir[0]) {
    if (!append(dir)) { out[0] = '\0'; return 34; }
    if (out[pos - 1] != '\\' && out[pos - 1] != '/') {
      if (!append("\\")) { out[0] = '\0'; return 34; }
    }
  }
  if (!append(fname)) { out[0] = '\0'; return 34; }
  if (ext && ext[0]) {
    if (ext[0] != '.' && !append(".")) { out[0] = '\0'; return 34; }
    if (!append(ext)) { out[0] = '\0'; return 34; }
  }
  return 0;
}
static char* TRT_GUEST_ABI crt_s3_gcvt(double val, int digits, char* buf) {
  if (!buf) return nullptr;
  if (digits < 1) digits = 1;
  snprintf(buf, 64, "%.*g", digits, val);
  return buf;
}
static i32 TRT_GUEST_ABI crt_s3_memcpy_s(void* dst, u64 dstsz, const void* src, u64 count) {
  if (count == 0) return 0;
  if (!dst || !src) return 22;
  if (count > dstsz) { memset(dst, 0, static_cast<size_t>(dstsz)); return 34; }
  memcpy(dst, src, static_cast<size_t>(count));
  return 0;
}
static i32 TRT_GUEST_ABI crt_s3_wcscat_s(u16* dst, u64 dstsz, const u16* src) {
  if (!dst || !src || dstsz == 0) return 22;
  u64 dlen = 0;
  while (dlen < dstsz && dst[dlen]) ++dlen;
  if (dlen == dstsz) { dst[0] = 0; return 22; }
  u64 slen = 0;
  while (src[slen]) ++slen;
  if (dlen + slen + 1 > dstsz) { dst[0] = 0; return 34; }
  memcpy(dst + dlen, src, (slen + 1) * sizeof(u16));
  return 0;
}
static char* TRT_GUEST_ABI crt_s3_strtok(char* str, const char* delim) {
  static thread_local char* s_tok = nullptr;
  if (!delim) return nullptr;
  char* p = str ? str : s_tok;
  if (!p) return nullptr;
  while (*p && strchr(delim, *p)) ++p;
  if (!*p) { s_tok = nullptr; return nullptr; }
  char* start = p;
  while (*p && !strchr(delim, *p)) ++p;
  if (*p) { *p = '\0'; s_tok = p + 1; } else { s_tok = nullptr; }
  return start;
}
static u16* TRT_GUEST_ABI crt_s3_wcstok(u16* str, const u16* delim) {
  static thread_local u16* s_wtok = nullptr;
  if (!delim) return nullptr;
  auto in_delim = [&](u16 c) {
    for (const u16* d = delim; *d; ++d) if (*d == c) return true;
    return false;
  };
  u16* p = str ? str : s_wtok;
  if (!p) return nullptr;
  while (*p && in_delim(*p)) ++p;
  if (!*p) { s_wtok = nullptr; return nullptr; }
  u16* start = p;
  while (*p && !in_delim(*p)) ++p;
  if (*p) { *p = 0; s_wtok = p + 1; } else { s_wtok = nullptr; }
  return start;
}
static i32 TRT_GUEST_ABI crt_s3_mbsnbcpy_s(u8* dst, u64 dstsz, const u8* src, u64 count) {
  if (!dst || dstsz == 0) return 22;
  if (!src) { dst[0] = 0; return 22; }
  u64 n = (count < dstsz - 1) ? count : (dstsz - 1);
  u64 i = 0;
  for (; i < n && src[i]; ++i) dst[i] = src[i];
  dst[i] = 0;
  return 0;
}
static const u8* TRT_GUEST_ABI crt_s3_mbsstr(const u8* str, const u8* sub) {
  if (!str || !sub) return nullptr;
  return reinterpret_cast<const u8*>(strstr(reinterpret_cast<const char*>(str),
                                            reinterpret_cast<const char*>(sub)));
}
static i32 TRT_GUEST_ABI crt_s3_mbstowcs_s(u64* out_conv, u16* dst, u64 dstsz,
    const char* src, u64 max_count) {
  if (out_conv) *out_conv = 0;
  if (!src) return 22;
  size_t slen = strlen(src);
  size_t limit = (max_count == static_cast<u64>(-1)) ? slen : (slen < max_count ? slen : static_cast<size_t>(max_count));
  if (!dst) {
    if (out_conv) *out_conv = static_cast<u64>(limit + 1);
    return 0;
  }
  if (dstsz == 0) return 22;
  size_t copy = (limit < dstsz - 1) ? limit : static_cast<size_t>(dstsz - 1);
  for (size_t i = 0; i < copy; ++i) dst[i] = static_cast<u8>(src[i]);
  dst[copy] = 0;
  if (out_conv) *out_conv = static_cast<u64>(copy + 1);
  return 0;
}
static void* TRT_GUEST_ABI crt_s3_calloc_crt(u64 n, u64 sz) {
  return crt_calloc(n, sz);
}
static i32 TRT_GUEST_ABI crt_s3_gmtime64_s(win_tm* out_tm, const i64* timer) {
  if (!out_tm) return 22;
  if (!timer || *timer < 0) {
    memset(out_tm, 0xff, sizeof(*out_tm));
    return 22;
  }
  return trt_crt_gmtime64_fill(timer, (trt_crt_tm*)out_tm) == 0 ? 0 : 22;
}
static void* TRT_GUEST_ABI crt_s3_set_invalid_parameter_handler(void* fn) {
  static thread_local void* s_iph = nullptr;
  void* prev = s_iph;
  s_iph = fn;
  return prev;
}
static u32 TRT_GUEST_ABI crt_s3_set_abort_behavior(u32 flags, u32 mask) {
  static std::atomic<u32> s_abort_flags{1u};
  u32 old = s_abort_flags.load(std::memory_order_relaxed);
  u32 next = (old & ~mask) | (flags & mask);
  s_abort_flags.store(next, std::memory_order_relaxed);
  return old;
}
static void TRT_GUEST_ABI crt_s3_invalid_parameter_noinfo(void) {}
static i32 TRT_GUEST_ABI crt_s3_set_new_mode(i32 mode) {
  static std::atomic<i32> s_new_mode{0};
  return s_new_mode.exchange(mode, std::memory_order_relaxed);
}
static i32 TRT_GUEST_ABI crt_s3_crtUnhandledException(void* ep) {
  (void)ep;
  return 0;  // EXCEPTION_CONTINUE_SEARCH
}
static void TRT_GUEST_ABI crt_s3_crtTerminateProcess(u32 code) {
  crt__exit(static_cast<i32>(code));
}
static void TRT_GUEST_ABI crt_s3_qsort_s(void* base, u64 num, u64 width,
    i32 (TRT_GUEST_ABI* cmp)(void*, const void*, const void*), void* ctx) {
  if (!base || !cmp || num < 2 || width == 0) return;
  u8* arr = static_cast<u8*>(base);
  std::vector<u8> tmp(static_cast<size_t>(width));
  // Insertion/shell sort using guest ABI comparator with context.
  for (u64 gap = num / 2; gap > 0; gap /= 2) {
    for (u64 i = gap; i < num; ++i) {
      memcpy(tmp.data(), arr + i * width, static_cast<size_t>(width));
      u64 j = i;
      while (j >= gap && cmp(ctx, arr + (j - gap) * width, tmp.data()) > 0) {
        memcpy(arr + j * width, arr + (j - gap) * width, static_cast<size_t>(width));
        j -= gap;
      }
      memcpy(arr + j * width, tmp.data(), static_cast<size_t>(width));
    }
  }
}
static i32 TRT_GUEST_ABI crt_s3_type_info_eq(const void* a, const void* b) {
  if (a == b) return 1;
  if (!a || !b) return 0;
  // MSVC type_info layout: vptr + _M_data + char _M_d_name[].
  const char* na = reinterpret_cast<const char*>(a) + 2 * sizeof(void*);
  const char* nb = reinterpret_cast<const char*>(b) + 2 * sizeof(void*);
  return strcmp(na, nb) == 0 ? 1 : 0;
}
static i32 TRT_GUEST_ABI crt_s3_lseek(i32 fd, i32 offset, i32 origin) {
  return static_cast<i32>(crt__lseeki64(fd, offset, origin));
}
static void TRT_GUEST_ABI crt_s3_lock(i32 locknum) { crt_lock(locknum); }
static void TRT_GUEST_ABI crt_s3_unlock(i32 locknum) { crt_unlock(locknum); }
static void* TRT_GUEST_ABI crt_s3_malloc_crt(u64 sz) { return crt_malloc(sz); }
static void* TRT_GUEST_ABI crt_s3_encoded_null(void) { return crt__encoded_null(); }
static void TRT_GUEST_ABI crt_s3_crt_debugger_hook(i32 reserved) { (void)reserved; }
static void TRT_GUEST_ABI crt_s3_clean_type_info_names_internal(void* p) { (void)p; }
static i32 g_crt_s3_adjust_fdiv = 0;

static void* TRT_GUEST_ABI crt___RTDynamicCast(void* inptr, i32 vf_delta, void* src_type,
                                               void* target_type, i32 is_reference);

// ---- run389: libstdc++-6 / libgcc (OnyxSchool MinGW surface) ------------
// std::__cxx11::basic_string<char> real layout: { char* _M_p;
// size_t _M_string_length; union { char _M_buf[16];
// size_t _M_allocated_capacity; }; } with SSO capacity 15. The core
// mutators below implement that layout for real over crt_malloc, so a
// MinGW guest's strings behave exactly as libstdc++ would leave them.
struct gxx_string {
  char* ptr;
  u64 len;
  union { char buf[16]; u64 cap; };
};
static bool gxx_is_local(const gxx_string* s) {
  return s->ptr == s->buf;
}
static u64 gxx_capacity(const gxx_string* s) {
  return gxx_is_local(s) ? 15 : s->cap;
}
static void gxx_ensure(gxx_string* s, u64 need) {
  if (need <= gxx_capacity(s)) return;
  u64 cap = gxx_capacity(s) * 2;
  if (cap < need) cap = need;
  char* np = (char*)crt_malloc(cap + 1);
  if (!np) {  // std::bad_alloc has no EH runtime to land in
    trt_core_log("libstdc++: basic_string allocation failed -> abort");
    crt_abort();
  }
  memcpy(np, s->ptr, (size_t)s->len + 1);
  if (!gxx_is_local(s)) crt_free(s->ptr);
  s->ptr = np;
  s->cap = cap;
}
// _M_create(capacity&, old_capacity): allocate capacity+1, growing
// the request the way libstdc++ does (at least double when growing).
static char* TRT_GUEST_ABI gxx_string_create(gxx_string* s, u64* capacity,
                                             u64 old_capacity) {
  (void)s;
  u64 want = capacity ? *capacity : 0;
  if (want > old_capacity && want < old_capacity * 2)
    want = old_capacity * 2;
  char* np = (char*)crt_malloc(want + 1);
  if (!np) {
    trt_core_log("libstdc++: _M_create allocation failed -> abort");
    crt_abort();
  }
  if (capacity) *capacity = want;
  return np;
}
static void TRT_GUEST_ABI gxx_string_dispose(gxx_string* s) {
  if (s && !gxx_is_local(s)) crt_free(s->ptr);
}
static void TRT_GUEST_ABI gxx_string_move_ctor(gxx_string* s,
                                               gxx_string* other) {
  *s = *other;
  if (gxx_is_local(other)) s->ptr = s->buf;
  other->ptr = other->buf;
  other->len = 0;
  other->buf[0] = 0;
}
static gxx_string* TRT_GUEST_ABI gxx_string_assign(gxx_string* s,
                                                   const gxx_string* other) {
  if (s != other) {
    gxx_ensure(s, other->len);
    memcpy(s->ptr, other->ptr, (size_t)other->len + 1);
    s->len = other->len;
  }
  return s;
}
static gxx_string* TRT_GUEST_ABI gxx_string_m_append(gxx_string* s,
                                                     const char* p, u64 n) {
  if (!p) n = 0;
  gxx_ensure(s, s->len + n);
  if (n) memcpy(s->ptr + s->len, p, (size_t)n);
  s->len += n;
  s->ptr[s->len] = 0;
  return s;
}
static gxx_string* TRT_GUEST_ABI gxx_string_append(gxx_string* s,
                                                   const char* p) {
  return gxx_string_m_append(s, p, p ? strlen(p) : 0);
}
static gxx_string* TRT_GUEST_ABI gxx_string_m_replace(gxx_string* s, u64 pos,
                                                      u64 len1, const char* p,
                                                      u64 len2) {
  if (pos > s->len) pos = s->len;
  if (len1 > s->len - pos) len1 = s->len - pos;
  const u64 new_len = s->len - len1 + len2;
  gxx_ensure(s, new_len);
  memmove(s->ptr + pos + len2, s->ptr + pos + len1,
          (size_t)(s->len - pos - len1) + 1);
  if (len2 && p) memcpy(s->ptr + pos, p, (size_t)len2);
  s->len = new_len;
  s->ptr[s->len] = 0;
  return s;
}
static gxx_string* TRT_GUEST_ABI gxx_string_m_erase(gxx_string* s, u64 pos,
                                                    u64 n) {
  if (pos > s->len) pos = s->len;
  if (n > s->len - pos) n = s->len - pos;
  memmove(s->ptr + pos, s->ptr + pos + n,
          (size_t)(s->len - pos - n) + 1);
  s->len -= n;
  return s;
}
static void TRT_GUEST_ABI gxx_string_resize(gxx_string* s, u64 n, char c) {
  if (n > s->len) {
    gxx_ensure(s, n);
    memset(s->ptr + s->len, c, (size_t)(n - s->len));
  }
  s->len = n;
  s->ptr[n] = 0;
}
static void TRT_GUEST_ABI gxx_string_reserve(gxx_string* s, u64 n) {
  gxx_ensure(s, n);
}
static u64 TRT_GUEST_ABI gxx_string_find(const gxx_string* s, const char* p,
                                         u64 pos, u64 n) {
  if (!p || pos > s->len || n > s->len - pos) return ~0ull;
  for (u64 i = pos; i + n <= s->len; ++i)
    if (memcmp(s->ptr + i, p, (size_t)n) == 0) return i;
  return ~0ull;
}
static u64 TRT_GUEST_ABI gxx_string_rfind(const gxx_string* s, const char* p,
                                          u64 pos, u64 n) {
  if (!p || n > s->len) return ~0ull;
  u64 i = s->len - n;
  if (pos < i) i = pos;
  for (;;) {
    if (memcmp(s->ptr + i, p, (size_t)n) == 0) return i;
    if (i == 0) return ~0ull;
    --i;
  }
}
// __throw_* / _Unwind_Resume: there is no Itanium EH runtime to catch
// or resume into, so continuing would corrupt the guest. Terminate
// with the reason in the log, exactly like an uncaught exception.
static void TRT_GUEST_ABI gxx_throw_terminate(const char* what) {
  char line[192];
  snprintf(line, sizeof(line), "libstdc++: %s -> abort (no EH runtime)",
           what ? what : "__throw");
  trt_core_log(line);
  crt_abort();
}
static void TRT_GUEST_ABI gxx_throw_bad_cast(void) {
  gxx_throw_terminate("__throw_bad_cast");
}
static void TRT_GUEST_ABI gxx_throw_logic_error(const char* m) {
  gxx_throw_terminate(m ? m : "__throw_logic_error");
}
static void TRT_GUEST_ABI gxx_throw_length_error(const char* m) {
  gxx_throw_terminate(m ? m : "__throw_length_error");
}
static void TRT_GUEST_ABI gxx_throw_out_of_range(const char* m) {
  gxx_throw_terminate(m ? m : "__throw_out_of_range");
}
static void TRT_GUEST_ABI gxx_throw_invalid_argument(const char* m) {
  gxx_throw_terminate(m ? m : "__throw_invalid_argument");
}
static void TRT_GUEST_ABI gxx_throw_out_of_range_fmt(const char* fmt, ...) {
  (void)fmt;
  gxx_throw_terminate("__throw_out_of_range_fmt");
}
static void TRT_GUEST_ABI gxx_unwind_resume(void* exc) {
  (void)exc;
  gxx_throw_terminate("_Unwind_Resume");
}

// ---- run391: OnyxSchool remainder -------------------------------------
// libstdc++ iostream/locale entry points. Guest object layouts for
// basic_ios/basic_filebuf are NOT guessed: no member offset in guest
// memory is written. Instead each stream object the guest constructs
// gets real state in a side table keyed by its address -- an actual
// crt FILE* for filebufs (opened through the VFS fopen), an actual
// growable byte buffer for stringbufs, and real iostate bits. The
// named entry points below operate on that state for real; inline
// guest accesses to libstdc++ members (rdstate() etc.) still cannot
// see it, so the OnyxSchool pattern is NOT claimed fixed.
struct gxx_stream {
  void* self = nullptr;
  void* file = nullptr;      // crt FILE* (guest handle) when open
  i32 state = 0;             // iostate bits: bad=1 eof=2 fail=4
  i32 mode = 0;              // ios::openmode bits as passed
  char* buf = nullptr;       // stringbuf backing store
  u64 buf_len = 0;
  u64 buf_cap = 0;
  u64 read_pos = 0;
  bool is_stringbuf = false;
};
static gxx_stream g_gxx_streams[64];
static gxx_stream* gxx_stream_for(void* self, bool create) {
  if (!self) return nullptr;
  for (auto& s : g_gxx_streams)
    if (s.self == self) return &s;
  if (!create) return nullptr;
  for (auto& s : g_gxx_streams)
    if (!s.self) { s = gxx_stream{}; s.self = self; return &s; }
  return nullptr;
}
static void gxx_stream_release(gxx_stream* s) {
  if (!s) return;
  if (s->file) { crt_fclose(s->file); s->file = nullptr; }
  if (s->buf) { crt_free(s->buf); s->buf = nullptr; }
  s->buf_len = s->buf_cap = s->read_pos = 0;
  s->state = 0;
  s->self = nullptr;
}
static bool gxx_buf_append(gxx_stream* s, const char* p, u64 n) {
  if (s->buf_len + n + 1 > s->buf_cap) {
    u64 cap = s->buf_cap ? s->buf_cap * 2 : 64;
    while (cap < s->buf_len + n + 1) cap *= 2;
    char* np = (char*)crt_malloc(cap);
    if (!np) return false;
    if (s->buf_len) memcpy(np, s->buf, (size_t)s->buf_len);
    if (s->buf) crt_free(s->buf);
    s->buf = np;
    s->buf_cap = cap;
  }
  if (n) memcpy(s->buf + s->buf_len, p, (size_t)n);
  s->buf_len += n;
  s->buf[s->buf_len] = 0;
  return true;
}
// Write path shared by ostream entry points: real file write, real
// stringbuf append, or honest failbit when no sink is open.
static void gxx_stream_write(gxx_stream* s, const char* p, u64 n) {
  if (!s) return;
  if (s->file) {
    if (n && crt_fwrite(p, 1, n, s->file) != n) s->state |= 1;  // badbit
  } else if (s->is_stringbuf) {
    if (!gxx_buf_append(s, p, n)) s->state |= 1;
  } else {
    s->state |= 4;  // failbit: no open sink
  }
}
// Read one whitespace-delimited token / line from the real sink.
// Returns bytes stored (excluding the NUL we append).
static u64 gxx_stream_read_token(gxx_stream* s, char* out, u64 cap,
                                 bool whole_line, char delim) {
  u64 stored = 0;
  if (!s || !out || cap == 0) return 0;
  auto next_char = [&]() -> int {
    if (s->file) return crt_fgetc(s->file);
    if (s->is_stringbuf && s->read_pos < s->buf_len)
      return (u8)s->buf[s->read_pos++];
    return -1;
  };
  int c = next_char();
  if (!whole_line)
    while (c == ' ' || c == '\t' || c == '\n' || c == '\r') c = next_char();
  bool any = false;
  while (c >= 0) {
    any = true;
    if (whole_line ? (c == delim) : (c == ' ' || c == '\t' || c == '\n' ||
                                      c == '\r'))
      break;
    if (stored + 1 < cap) out[stored++] = (char)c;
    c = next_char();
  }
  out[stored] = 0;
  if (c < 0) s->state |= 2;        // eofbit
  if (!any || stored == 0) {
    if (!whole_line || !any) s->state |= 4;  // failbit: nothing extracted
  }
  return stored;
}

// locale: the guest copy-ctor is inline and bumps _M_impl->_M_refcount,
// so hand it a real zeroed impl block with refcount 1 at offset 0.
struct gxx_locale_impl { i32 refcount; i32 pad; void* slots[14]; };
static void TRT_GUEST_ABI gxx_locale_ctor(void* self) {
  if (!self) return;
  auto* impl = (gxx_locale_impl*)crt_malloc(sizeof(gxx_locale_impl));
  if (!impl) { *(void**)self = nullptr; return; }
  memset(impl, 0, sizeof(*impl));
  impl->refcount = 1;
  *(void**)self = impl;
}
static void TRT_GUEST_ABI gxx_locale_dtor(void* self) {
  if (!self) return;
  auto* impl = *(gxx_locale_impl**)self;
  if (impl && --impl->refcount <= 0) crt_free(impl);
  *(void**)self = nullptr;
}
// ctype<char>::_M_widen_init: no widen table is fabricated; the facet
// keeps its zeroed state and widen() falls back to identity in guest
// inline code when _M_widen_ok is false. Nothing to initialise here.
static void TRT_GUEST_ABI gxx_ctype_widen_init(const void* self) {
  (void)self;
}
// ios_base / basic_ios lifecycle + state.
static void TRT_GUEST_ABI gxx_ios_base_ctor(void* self) {
  gxx_stream_for(self, true);
}
static void TRT_GUEST_ABI gxx_ios_base_dtor(void* self) {
  gxx_stream_release(gxx_stream_for(self, false));
}
static void TRT_GUEST_ABI gxx_basic_ios_init(void* self, void* streambuf) {
  // The streambuf subobject may carry the open file; adopt its state
  // so ostream/istream entry points (keyed by the ios address the
  // guest passes, which for ifstream/ofstream is the same object)
  // reach the real sink. Distinct addresses share by pointer copy.
  gxx_stream* s = gxx_stream_for(self, true);
  gxx_stream* sb = gxx_stream_for(streambuf, false);
  if (s && sb && sb != s) {
    // Transfer ownership: both dtors release their side entry, so
    // the FILE* must live in exactly one of them (no double fclose).
    if (!s->file) { s->file = sb->file; sb->file = nullptr; }
    if (!s->is_stringbuf && sb->is_stringbuf) {
      s->is_stringbuf = true;
      if (sb->buf) gxx_buf_append(s, sb->buf, sb->buf_len);
    }
  }
  if (s) s->state = 0;
}
static void TRT_GUEST_ABI gxx_basic_ios_clear(void* self, i32 state) {
  gxx_stream* s = gxx_stream_for(self, true);
  if (!s) return;
  s->state = state;
  if (state != 0 && !s->file && !s->is_stringbuf) s->state |= 4;
}
// basic_filebuf / __basic_file.
static void TRT_GUEST_ABI gxx_filebuf_ctor(void* self) {
  gxx_stream_for(self, true);
}
static void TRT_GUEST_ABI gxx_filebuf_dtor(void* self) {
  gxx_stream_release(gxx_stream_for(self, false));
}
static void* TRT_GUEST_ABI gxx_filebuf_open(void* self, const char* path,
                                            i32 mode) {
  gxx_stream* s = gxx_stream_for(self, true);
  if (!s || !path) return nullptr;
  if (s->file) { crt_fclose(s->file); s->file = nullptr; }
  // ios::openmode: app=1 binary=4 in=8 out=16 trunc=32 ate=2
  char m[4] = {0, 0, 0, 0};
  int i = 0;
  if ((mode & 8) && (mode & 16)) m[i++] = (mode & 32) ? 'w' : 'r';
  else if (mode & 1) m[i++] = 'a';
  else if (mode & 16) m[i++] = 'w';
  else m[i++] = 'r';
  if ((mode & 8) && (mode & 16)) m[i++] = '+';
  if (mode & 4) m[i++] = 'b';
  s->file = crt_fopen(path, m);
  s->mode = mode;
  if (!s->file) { s->state |= 4; return nullptr; }
  s->state = 0;
  return self;
}
static void* TRT_GUEST_ABI gxx_filebuf_close(void* self) {
  gxx_stream* s = gxx_stream_for(self, false);
  if (!s || !s->file) return nullptr;
  int rc = crt_fclose(s->file);
  s->file = nullptr;
  return rc == 0 ? self : nullptr;
}
// ifstream/ofstream/stringstream dtors: release side state. Their
// ctors are guest-inline apart from the filebuf/basic_ios pieces
// above, except ifstream(const char*, openmode) which is exported.
static void TRT_GUEST_ABI gxx_ifstream_ctor(void* self, const char* path,
                                            i32 mode) {
  gxx_stream* s = gxx_stream_for(self, true);
  if (s && path) gxx_filebuf_open(self, path, mode | 8);
}
static void TRT_GUEST_ABI gxx_stream_dtor(void* self) {
  gxx_stream_release(gxx_stream_for(self, false));
}
// basic_stringbuf::_M_sync(p, len, cap): adopt the guest string bytes
// as the buffer content (real copy), report success.
static i32 TRT_GUEST_ABI gxx_stringbuf_sync(void* self, char* p, u64 len,
                                            u64 cap) {
  (void)cap;
  gxx_stream* s = gxx_stream_for(self, true);
  if (!s) return -1;
  s->is_stringbuf = true;
  s->buf_len = 0;
  s->read_pos = 0;
  if (p && len && !gxx_buf_append(s, p, len)) return -1;
  return 0;
}
// ostream entry points.
static void* TRT_GUEST_ABI gxx_ostream_write(void* self, const char* p,
                                             i64 n) {
  if (n > 0) gxx_stream_write(gxx_stream_for(self, true), p, (u64)n);
  return self;
}
static void* TRT_GUEST_ABI gxx_ostream_insert_streambuf(void* self,
                                                        void* sb) {
  gxx_stream* s = gxx_stream_for(self, true);
  gxx_stream* src = gxx_stream_for(sb, false);
  if (s && src && src->is_stringbuf && src->buf)
    gxx_stream_write(s, src->buf, src->buf_len);
  else if (s)
    s->state |= 4;
  return self;
}
static void* TRT_GUEST_ABI gxx_ostream_insert_int(void* self, i32 v) {
  char tmp[32];
  int n = snprintf(tmp, sizeof(tmp), "%d", v);
  if (n > 0) gxx_stream_write(gxx_stream_for(self, true), tmp, (u64)n);
  return self;
}
static void* TRT_GUEST_ABI gxx_ostream_insert_bool(void* self, bool v) {
  gxx_stream_write(gxx_stream_for(self, true), v ? "1" : "0", 1);
  return self;
}
static void* TRT_GUEST_ABI gxx_ostream_insert_double(void* self, double v) {
  char tmp[64];
  int n = snprintf(tmp, sizeof(tmp), "%g", v);
  if (n > 0) gxx_stream_write(gxx_stream_for(self, true), tmp, (u64)n);
  return self;
}
static void* TRT_GUEST_ABI gxx_ostream_insert_chars(void* self,
                                                    const char* p, i64 n) {
  if (n > 0 && p) gxx_stream_write(gxx_stream_for(self, true), p, (u64)n);
  return self;
}
// istream operator>>(int&) and std::getline.
static void* TRT_GUEST_ABI gxx_istream_extract_int(void* self, i32* out) {
  gxx_stream* s = gxx_stream_for(self, true);
  char tmp[64];
  if (s && out && gxx_stream_read_token(s, tmp, sizeof(tmp), false, 0) > 0) {
    char* end = nullptr;
    long v = strtol(tmp, &end, 0);
    if (end == tmp) s->state |= 4;  // failbit: no digits extracted
    else *out = (i32)v;
  } else if (s) {
    s->state |= 4;
  }
  return self;
}
static void* TRT_GUEST_ABI gxx_getline(void* is, gxx_string* out, char delim) {
  gxx_stream* s = gxx_stream_for(is, true);
  if (!s || !out) return is;
  // Extract into a scratch buffer, then assign through the real
  // basic_string mutators so the guest string layout stays correct.
  char* scratch = (char*)crt_malloc(65536);
  if (!scratch) { s->state |= 1; return is; }
  u64 n = gxx_stream_read_token(s, scratch, 65536, true, delim);
  out->len = 0;
  if (out->ptr) out->ptr[0] = 0;
  if (n) gxx_string_m_append(out, scratch, n);
  crt_free(scratch);
  return is;
}
// Vtable / construction-vtable data. Slots point at the real entry
// points above (dtor, overflow-append, sync) or honest EOF/-1
// returns; the guest sets its vptr from these, so a virtual call
// lands in working code instead of a null slot.
static i32 TRT_GUEST_ABI gxx_vt_eof(void* self) {
  (void)self;
  return -1;
}
static i32 TRT_GUEST_ABI gxx_vt_overflow(void* self, i32 c) {
  gxx_stream* s = gxx_stream_for(self, true);
  if (!s) return -1;
  if (c >= 0) {
    char ch = (char)c;
    gxx_stream_write(s, &ch, 1);
    if (s->state & 5) return -1;
  } else if (s->file) {
    crt_fflush(s->file);
  }
  return c;
}
static i32 TRT_GUEST_ABI gxx_vt_sync(void* self) {
  gxx_stream* s = gxx_stream_for(self, false);
  if (s && s->file) return crt_fflush(s->file) == 0 ? 0 : -1;
  return 0;
}
static void* const g_gxx_stringbuf_vtbl[] = {
    nullptr, nullptr,  // offset-to-top, RTTI (never read by guest code)
    (void*)&gxx_stream_dtor, (void*)&gxx_stream_dtor,
    (void*)&gxx_vt_overflow, (void*)&gxx_vt_eof,   // overflow, pbackfail
    (void*)&gxx_vt_eof, (void*)&gxx_vt_eof,        // showmanyc, xsgetn
    (void*)&gxx_vt_eof, (void*)&gxx_vt_eof,        // underflow, uflow
    (void*)&gxx_vt_eof, (void*)&gxx_vt_eof,        // xsputn, seekoff
    (void*)&gxx_vt_eof, (void*)&gxx_vt_eof,        // seekpos, setbuf
    (void*)&gxx_vt_sync, (void*)&gxx_vt_eof,       // sync, imbue
};
static void* const g_gxx_ifstream_vtt[] = {
    (void*)(g_gxx_stringbuf_vtbl + 2), (void*)(g_gxx_stringbuf_vtbl + 2),
    (void*)(g_gxx_stringbuf_vtbl + 2), (void*)(g_gxx_stringbuf_vtbl + 2),
};
static void* const g_gxx_ofstream_vtt[] = {
    (void*)(g_gxx_stringbuf_vtbl + 2), (void*)(g_gxx_stringbuf_vtbl + 2),
    (void*)(g_gxx_stringbuf_vtbl + 2), (void*)(g_gxx_stringbuf_vtbl + 2),
};
static void* const g_gxx_stringstream_vtt[] = {
    (void*)(g_gxx_stringbuf_vtbl + 2), (void*)(g_gxx_stringbuf_vtbl + 2),
    (void*)(g_gxx_stringbuf_vtbl + 2), (void*)(g_gxx_stringbuf_vtbl + 2),
    (void*)(g_gxx_stringbuf_vtbl + 2),
};

extern "C" int trt_bridge_register_msvcrt(void) {
  trt_set_ucrt_open_osfhandle((void*)&trt_ucrt_open_osfhandle);
  trt_module_register("msvcrt.dll", TRT_ROUTE_BUILTIN, k_msvcrt_fns,
                      (int)(sizeof(k_msvcrt_fns) / sizeof(k_msvcrt_fns[0])));
  // run389/391: MinGW C++ runtime modules (OnyxSchool): basic_string
  // core, throw/unwind terminators, and the stream/locale/filebuf
  // entry points over side-table state (guest layouts not guessed).
  static const trt_named_fn k_libstdcxx[] = {
    {"_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE9_M_createERyy",
     (void*)&gxx_string_create},
    {"_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE10_M_disposeEv",
     (void*)&gxx_string_dispose},
    {"_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEC1EOS4_",
     (void*)&gxx_string_move_ctor},
    {"_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE9_M_assignERKS4_",
     (void*)&gxx_string_assign},
    {"_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE6appendEPKc",
     (void*)&gxx_string_append},
    {"_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE9_M_appendEPKcy",
     (void*)&gxx_string_m_append},
    {"_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE10_M_replaceEyyPKcy",
     (void*)&gxx_string_m_replace},
    {"_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE8_M_eraseEyy",
     (void*)&gxx_string_m_erase},
    {"_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE6resizeEyc",
     (void*)&gxx_string_resize},
    {"_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE7reserveEy",
     (void*)&gxx_string_reserve},
    {"_ZNKSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE4findEPKcyy",
     (void*)&gxx_string_find},
    {"_ZNKSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE5rfindEPKcyy",
     (void*)&gxx_string_rfind},
    {"_ZSt16__throw_bad_castv", (void*)&gxx_throw_bad_cast},
    {"_ZSt19__throw_logic_errorPKc", (void*)&gxx_throw_logic_error},
    {"_ZSt20__throw_length_errorPKc", (void*)&gxx_throw_length_error},
    {"_ZSt20__throw_out_of_rangePKc", (void*)&gxx_throw_out_of_range},
    {"_ZSt24__throw_invalid_argumentPKc",
     (void*)&gxx_throw_invalid_argument},
    {"_ZSt24__throw_out_of_range_fmtPKcz",
     (void*)&gxx_throw_out_of_range_fmt},
    // run391: stream/locale/filebuf remainder (side-table state).
    {"_ZNKSt5ctypeIcE13_M_widen_initEv", (void*)&gxx_ctype_widen_init},
    {"_ZNSt6localeC1Ev", (void*)&gxx_locale_ctor},
    {"_ZNSt6localeD1Ev", (void*)&gxx_locale_dtor},
    {"_ZNSt8ios_baseC2Ev", (void*)&gxx_ios_base_ctor},
    {"_ZNSt8ios_baseD2Ev", (void*)&gxx_ios_base_dtor},
    {"_ZNSt9basic_iosIcSt11char_traitsIcEE4initEPSt15basic_streambufIcS1_E",
     (void*)&gxx_basic_ios_init},
    {"_ZNSt9basic_iosIcSt11char_traitsIcEE5clearESt12_Ios_Iostate",
     (void*)&gxx_basic_ios_clear},
    {"_ZNSt12__basic_fileIcED1Ev", (void*)&gxx_stream_dtor},
    {"_ZNSt13basic_filebufIcSt11char_traitsIcEEC1Ev",
     (void*)&gxx_filebuf_ctor},
    {"_ZNSt13basic_filebufIcSt11char_traitsIcEED1Ev",
     (void*)&gxx_filebuf_dtor},
    {"_ZNSt13basic_filebufIcSt11char_traitsIcEE4openEPKcSt13_Ios_Openmode",
     (void*)&gxx_filebuf_open},
    {"_ZNSt13basic_filebufIcSt11char_traitsIcEE5closeEv",
     (void*)&gxx_filebuf_close},
    {"_ZNSt14basic_ifstreamIcSt11char_traitsIcEEC1EPKcSt13_Ios_Openmode",
     (void*)&gxx_ifstream_ctor},
    {"_ZNSt14basic_ifstreamIcSt11char_traitsIcEED1Ev",
     (void*)&gxx_stream_dtor},
    {"_ZNSt14basic_ofstreamIcSt11char_traitsIcEED1Ev",
     (void*)&gxx_stream_dtor},
    {"_ZNSt7__cxx1115basic_stringbufIcSt11char_traitsIcESaIcEE7_M_syncEPcyy",
     (void*)&gxx_stringbuf_sync},
    {"_ZNSt7__cxx1118basic_stringstreamIcSt11char_traitsIcESaIcEED1Ev",
     (void*)&gxx_stream_dtor},
    {"_ZNSo5writeEPKcx", (void*)&gxx_ostream_write},
    {"_ZNSolsEPSt15basic_streambufIcSt11char_traitsIcEE",
     (void*)&gxx_ostream_insert_streambuf},
    {"_ZNSolsEi", (void*)&gxx_ostream_insert_int},
    {"_ZNSo9_M_insertIbEERSoT_", (void*)&gxx_ostream_insert_bool},
    {"_ZNSo9_M_insertIdEERSoT_", (void*)&gxx_ostream_insert_double},
    {"_ZSt16__ostream_insertIcSt11char_traitsIcEERSt13basic_ostreamIT_T0_ES6_PKS3_x",
     (void*)&gxx_ostream_insert_chars},
    {"_ZNSirsERi", (void*)&gxx_istream_extract_int},
    {"_ZSt7getlineIcSt11char_traitsIcESaIcEERSt13basic_istreamIT_T0_ES7_RNSt7__cxx1112basic_stringIS4_S5_T1_EES4_",
     (void*)&gxx_getline},
    {"_ZTVNSt7__cxx1115basic_stringbufIcSt11char_traitsIcESaIcEEE",
     (void*)g_gxx_stringbuf_vtbl},
    {"_ZTTSt14basic_ifstreamIcSt11char_traitsIcEE",
     (void*)g_gxx_ifstream_vtt},
    {"_ZTTSt14basic_ofstreamIcSt11char_traitsIcEE",
     (void*)g_gxx_ofstream_vtt},
    {"_ZTTNSt7__cxx1118basic_stringstreamIcSt11char_traitsIcESaIcEEE",
     (void*)g_gxx_stringstream_vtt},
  };
  trt_module_register("libstdc++-6.dll", TRT_ROUTE_BUILTIN, k_libstdcxx,
                      (int)(sizeof(k_libstdcxx) / sizeof(k_libstdcxx[0])));
  static const trt_named_fn k_libgcc[] = {
    {"_Unwind_Resume", (void*)&gxx_unwind_resume},
  };
  trt_module_register("libgcc_s_seh-1.dll", TRT_ROUTE_BUILTIN, k_libgcc,
                      (int)(sizeof(k_libgcc) / sizeof(k_libgcc[0])));

  // VC10's ABI-independent data and initialization surface for PE64.
  // Keep the allocator family together. Do not alias FILE, object layout,
  // C++ exception or exported data symbols to a different CRT generation.
  static const trt_named_fn k_vc10_fns[] = {
    {"_byteswap_ushort", (void*)&trt_crt_byteswap16},
    {"_byteswap_ulong", (void*)&trt_crt_byteswap32},
    {"_byteswap_uint64", (void*)&trt_crt_byteswap64},
    {"_rotl", (void*)&trt_crt_rotl32},
    {"_rotr", (void*)&trt_crt_rotr32},
    {"_lrotl", (void*)&trt_crt_rotl32},
    {"_lrotr", (void*)&trt_crt_rotr32},
    {"_rotl64", (void*)&trt_crt_rotl64},
    {"_rotr64", (void*)&trt_crt_rotr64},
    {"clearerr", (void*)&crt_clearerr},
    {"ferror", (void*)&crt_ferror},
    {"fopen_s", (void*)&crt_fopen_s},
    {"fread", (void*)&crt_fread},
    {"ftell", (void*)&crt_ftell},
    {"fwrite", (void*)&crt_fwrite},
    {"floor", (void*)&crt_floor},
    {"feof", (void*)&crt_feof},
    {"_vsnprintf_s", (void*)&crt__vsnprintf_s},
    {"strcpy_s", (void*)&crt_strcpy_s},
    {"strncpy_s", (void*)&crt_strncpy_s},
    {"wcsncpy_s", (void*)&crt_wcsncpy_s},
    {"__iob_func", (void*)&crt___iob_func},
    {"_amsg_exit", (void*)&crt__amsg_exit},
    {"_chmod", (void*)&crt__chmod},
    {"_fdopen", (void*)&crt__fdopen},
    {"_fileno", (void*)&crt__fileno},
    {"_fstat64", (void*)&crt__fstat64},
    {"_get_osfhandle", (void*)&crt__get_osfhandle},
    {"_gmtime64", (void*)&crt__gmtime64},
    {"_lseeki64", (void*)&crt__lseeki64},
    {"_read", (void*)&crt__read},
    {"_strdup", (void*)&crt__strdup},
    {"_stricmp", (void*)&crt__stricmp},
    {"_strnicmp", (void*)&crt__strnicmp},
    {"_strtoi64", (void*)&crt__strtoi64},
    {"_time64", (void*)&crt__time64},
    {"_timezone", (void*)&g_msvcrt_timezone},
    {"fflush", (void*)&crt_fflush},
    {"fgets", (void*)&crt_fgets},
    {"fprintf", (void*)&crt_fprintf},
    {"fputc", (void*)&crt_fputc},
    {"fputs", (void*)&crt_fputs},
    {"isalpha", (void*)&crt_isalpha},
    {"isdigit", (void*)&crt_isdigit},
    {"isgraph", (void*)&crt_isgraph},
    {"islower", (void*)&crt_islower},
    {"isprint", (void*)&crt_isprint},
    {"isspace", (void*)&crt_isspace},
    {"isupper", (void*)&crt_isupper},
    {"isxdigit", (void*)&crt_isxdigit},
    {"sscanf", (void*)&crt_sscanf},
    {"strerror", (void*)&crt_strerror},
    {"strerror_s", (void*)&crt_strerror_s},
    {"strncat", (void*)&crt_strncat},
    {"strncmp", (void*)&crt_strncmp},
    {"strrchr", (void*)&crt_strrchr},
    {"strtol", (void*)&crt_strtol},
    {"tolower", (void*)&crt_tolower},
    {"?_type_info_dtor_internal_method@type_info@@QEAAXXZ", (void*)&crt__type_info_dtor},
    {"__C_specific_handler", (void*)&trt_crt_C_specific_handler},
    {"__CppXcptFilter", (void*)&crt___CppXcptFilter},
    {"__dllonexit", (void*)&crt___dllonexit},
    {"__sys_nerr", (void*)&crt___sys_nerr},
    {"_encoded_null", (void*)&crt__encoded_null},
    {"_environ", (void*)&g_msvcrt_environ},
    {"_open", (void*)&crt__open},
    {"_setmode", (void*)&crt__setmode},
    {"fgetc", (void*)&crt_fgetc},
      {"malloc", (void*)&crt_malloc}, {"_malloc_crt", (void*)&crt_malloc},
      {"calloc", (void*)&crt_calloc}, {"realloc", (void*)&crt_realloc},
      {"free", (void*)&crt_free},
      {"strncpy", (void*)&crt_strncpy}, {"strchr", (void*)&crt_strchr},
      {"strstr", (void*)&crt_strstr}, {"strtoul", (void*)&crt_strtoul},
      {"isalnum", (void*)&crt_isalnum}, {"ceil", (void*)&crt_ceil},
      {"frexp", (void*)&crt_frexp}, {"fmodf", (void*)&crt_fmodf},
      {"log10f", (void*)&crt_log10f}, {"_finite", (void*)&crt__finite},
      {"_errno", (void*)&crt__errno}, {"_lock", (void*)&crt_lock},
      {"_unlock", (void*)&crt_unlock},
      {"_getpid", (void*)&crt__getpid}, {"_initterm", (void*)&crt__initterm},
      {"_initterm_e", (void*)&crt__initterm_e}, {"_vsnprintf", (void*)&crt_vc10_vsnprintf},
      {"??3@YAXPEAX@Z", (void*)&crt_free},
      {"?terminate@@YAXXZ", (void*)&crt_vc10_terminate},
      {"_wassert", (void*)&crt__wassert},
      {"__clean_type_info_names_internal", (void*)&crt_noop_ptr},
      {"__crt_debugger_hook", (void*)&crt_debugger_hook},
      // Slay the Spire jvm.dll imports (telemetry guest_fault jvm.dll+0x27b1da):
      // the last 6 of its 48 MSVCR100 static imports; the other 42 were
      // already covered by the Wine-port CRT core.
      {"memcpy", (void*)&crt_memcpy},
      {"memset", (void*)&crt_memset},
      {"sprintf", (void*)&crt_sprintf},
      {"_beginthreadex", (void*)&crt__beginthreadex},
      {"_onexit", (void*)&crt__onexit},
      {"_purecall", (void*)&crt__purecall},
      // Monaco (telemetry host_fault 0xc0000005 tiramisu.exe+0x48bd31,
      // 0.2.41.0): the last 7 of its 44 MSVCR100 static imports; the other
      // 37 already resolve. fseek/fclose/fopen/_close/qsort reuse the
      // msvcrt core; _crt_debugger_hook is the single-underscore alias of
      // __crt_debugger_hook; _except_handler4_common is the x86 SEH frame
      // handler — the same ExceptionContinueSearch compromise as
      // __CxxFrameHandler4 (no funclet walk on the console).
      {"fseek", (void*)&crt_fseek},
      {"fclose", (void*)&crt_fclose},
      {"fopen", (void*)&crt_fopen},
      {"_close", (void*)&crt__close},
      {"_dup", (void*)&crt__dup},
      {"qsort", (void*)&crt_qsort},
      {"_crt_debugger_hook", (void*)&crt_debugger_hook},
      {"_except_handler4_common", (void*)&trt_crt_C_specific_handler},
      // Borderlands 2 (telemetry host_fault 0xc0000005 tiramisu.exe+0x4dc811,
      // 0.2.51.0): the last 20 of its 25 MSVCR100 static imports (the other
      // 5 land in their own bridges). All reuse the msvcrt core; the
      // exception names carry their PE32 manglings — the x64 table carries
      // the QEAA forms. Same compromise as Monaco's _except_handler4_common
      // above: the PE32 trap lane answers runtime calls; these entries make
      // the load-time bind succeed so the host never faults resolving them.
      {"_CIsqrt", (void*)&crt__CIsqrt},
      {"_CIsin", (void*)&crt__CIsin},
      {"_CIpow", (void*)&crt__CIpow},
      {"??0exception@std@@QAE@ABQBD@Z", (void*)&crt_exception_ctor_msg},
      {"??0exception@std@@QAE@ABV01@@Z", (void*)&crt_exception_ctor_copy},
      {"??1exception@std@@UAE@XZ", (void*)&crt_exception_dtor},
      {"?what@exception@std@@UBEPBDXZ", (void*)&crt_exception_what},
      {"?_type_info_dtor_internal_method@type_info@@QAEXXZ", (void*)&crt__type_info_dtor},
      {"_CxxThrowException", (void*)&crt__CxxThrowException},
      {"__CxxFrameHandler3", (void*)&trt_CxxFrameHandler3},
      // Run 96 OutlastLauncher.exe (PE32): its 14 named MSVCR100 imports.
      {"_configthreadlocale", (void*)&crt__configthreadlocale},
      {"_commode", (void*)&g_msvcrt_commode},
      {"_fmode", (void*)&g_msvcrt_fmode},
      {"__set_app_type", (void*)&crt___set_app_type},
      {"_invoke_watson", (void*)&crt__invoke_watson},
      {"_controlfp_s", (void*)&crt__controlfp_s},
      {"__winitenv", (void*)&g_msvcrt_winitenv},
      {"exit", (void*)&crt_exit},
      {"_XcptFilter", (void*)&crt__XcptFilter},
      {"_exit", (void*)&crt__exit},
      {"_cexit", (void*)&crt__cexit},
      {"_c_exit", (void*)&crt__c_exit},
      {"__wgetmainargs", (void*)&crt___wgetmainargs},
      {"_wcsicmp", (void*)&crt__wcsicmp},
      {"__setusermatherr", (void*)&crt___setusermatherr},
      {"printf", (void*)&crt_s3_printf},
      {"wprintf", (void*)&crt_s3_wprintf},
      {"strtod", (void*)&crt_s3_strtod},
      {"toupper", (void*)&crt_toupper},
      {"_wtoi", (void*)&crt_s3_wtoi},
      {"_wtoll", (void*)&crt_s3_wtoll},
      {"ldexp", (void*)&crt_ldexp},
      {"abs", (void*)&crt_abs},
      {"memcmp", (void*)&crt_memcmp},
      {"strcat", (void*)&crt_strcat},
      {"strlen", (void*)&crt_strlen},
      {"strcpy", (void*)&crt_strcpy},
      {"_write", (void*)&crt__write},
      {"_isatty", (void*)&crt__isatty},
      {"_lseek", (void*)&crt_s3_lseek},
      {"sin", (void*)&crt_sin},
      {"cos", (void*)&crt_cos},
      {"__RTDynamicCast", (void*)&crt___RTDynamicCast},
      {"_strupr", (void*)&crt_s3_strupr},
      {"_strupr_s", (void*)&crt_s3_strupr_s},
      {"_wcsupr", (void*)&crt_s3_wcsupr},
      {"_wcsupr_s", (void*)&crt_s3_wcsupr_s},
      {"_wcslwr_s", (void*)&crt_s3_wcslwr_s},
      {"modf", (void*)&crt_modf},
      {"_atoi64", (void*)&crt_s3_atoi64},
      {"_wsplitpath", (void*)&crt_s3_wsplitpath},
      {"_makepath_s", (void*)&crt_s3_makepath_s},
      {"sscanf_s", (void*)&crt_sscanf_s},
      {"_i64toa", (void*)&crt_s3_i64toa},
      {"_ui64toa", (void*)&crt_s3_ui64toa},
      {"_itow", (void*)&crt_s3_itow},
      {"_itow_s", (void*)&crt_s3_itow_s},
      {"_ltow", (void*)&crt_s3_itow},
      {"_ultow", (void*)&crt_s3_ultow},
      {"qsort_s", (void*)&crt_s3_qsort_s},
      {"_gcvt", (void*)&crt_s3_gcvt},
      {"_mbsnbcpy_s", (void*)&crt_s3_mbsnbcpy_s},
      {"_mbsstr", (void*)&crt_s3_mbsstr},
      {"mbstowcs_s", (void*)&crt_s3_mbstowcs_s},
      {"strtok", (void*)&crt_s3_strtok},
      {"wcstok", (void*)&crt_s3_wcstok},
      {"memcpy_s", (void*)&crt_s3_memcpy_s},
      {"wcscat_s", (void*)&crt_s3_wcscat_s},
      {"_calloc_crt", (void*)&crt_s3_calloc_crt},
      {"_malloc_crt", (void*)&crt_s3_malloc_crt},
      {"_gmtime64_s", (void*)&crt_s3_gmtime64_s},
      {"_set_invalid_parameter_handler", (void*)&crt_s3_set_invalid_parameter_handler},
      {"_set_abort_behavior", (void*)&crt_s3_set_abort_behavior},
      {"_invalid_parameter_noinfo", (void*)&crt_s3_invalid_parameter_noinfo},
      {"??8type_info@@QBE_NABV0@@Z", (void*)&crt_s3_type_info_eq},
      {"_encode_pointer", (void*)&crt__encode_pointer},
      {"_decode_pointer", (void*)&crt__decode_pointer},
      {"_encoded_null", (void*)&crt_s3_encoded_null},
      {"_lock", (void*)&crt_s3_lock},
      {"_unlock", (void*)&crt_s3_unlock},
      {"_crt_debugger_hook", (void*)&crt_s3_crt_debugger_hook},
      {"__clean_type_info_names_internal", (void*)&crt_s3_clean_type_info_names_internal},
      {"_except_handler4_common", (void*)&trt_crt_C_specific_handler},
      {"_setjmp3", (void*)&crt__setjmp},
      // Lane 3 Wine POSIX/CRT forwarding
    {"_wopen", (void*)&crt__wopen},
    {"_sopen_s", (void*)&crt__sopen_s},
    {"_wsopen_s", (void*)&crt__wsopen_s},
    {"_chsize_s", (void*)&crt__chsize_s},
    {"_dup2", (void*)&crt__dup2},
    {"_pipe", (void*)&crt__pipe},
    {"_eof", (void*)&crt__eof},
    {"_commit", (void*)&crt__commit},
    {"_tell", (void*)&crt__tell},
    {"_locking", (void*)&crt__locking},
    {"_access_s", (void*)&crt__access_s},
    {"_waccess_s", (void*)&crt__waccess_s},
    {"_utime64", (void*)&crt__utime64},
    {"_wutime64", (void*)&crt__wutime64},
    {"_futime64", (void*)&crt__futime64},
    {"_splitpath_s", (void*)&crt__splitpath_s},
    {"_wsplitpath_s", (void*)&crt__wsplitpath_s},
    {"_wmakepath_s", (void*)&crt__wmakepath_s},
    {"_mktemp_s", (void*)&crt__mktemp_s},
    {"_popen", (void*)&crt__popen},
    {"_wpopen", (void*)&crt__wpopen},
    {"_pclose", (void*)&crt__pclose},
    {"_localtime64_s", (void*)&crt__localtime64_s},
    {"_mkgmtime64", (void*)&crt__mkgmtime64},
    {"_ftime64_s", (void*)&crt__ftime64_s},
    {"_difftime64", (void*)&crt_difftime},
    {"_strftime_l", (void*)&crt__strftime_l},
    {"_get_timezone", (void*)&crt__get_timezone},
    {"_get_daylight", (void*)&crt__get_daylight},
    {"_stricmp_l", (void*)&crt__stricmp_l},
    {"_strnicmp_l", (void*)&crt__strnicmp_l},
    {"_strtod_l", (void*)&crt__strtod_l},
    {"_wcsicmp_l", (void*)&crt__wcsicmp_l},
    {"cbrt", (void*)&crt_cbrt},
    {"expm1", (void*)&crt_expm1},
    {"log1p", (void*)&crt_log1p},
    {"fma", (void*)&crt_fma},
    {"fmax", (void*)&crt_fmax},
    {"fmin", (void*)&crt_fmin},
    {"copysign", (void*)&crt_copysign},
    {"nextafter", (void*)&crt_nextafter},
    {"hypot", (void*)&crt_hypot},
    {"_fpclassf", (void*)&crt__fpclassf},
    {"wcsncpy_s", (void*)&crt_wcsncpy_s},
    {"strerror_s", (void*)&crt_strerror_s},
};
  trt_module_register("msvcr100.dll", TRT_ROUTE_BUILTIN, k_vc10_fns,
                      (int)(sizeof(k_vc10_fns) / sizeof(k_vc10_fns[0])));
  // Wine forwarder pattern: msvcr80.dll forwards to the one msvcrt core.
  // Sweep #2: cover Worms Crazy Golf (v0.2.54.0 code-19) and general VS2005 CRT imports.
  static const trt_named_fn k_vc80_fns[] = {
    {"__iob_func", (void*)&crt___iob_func},
    {"_fileno", (void*)&crt__fileno},
    {"_mkdir", (void*)&crt__mkdir},
    {"_snprintf", (void*)&crt__snprintf},
    {"_strtoui64", (void*)&crt__strtoui64},
    {"_time64", (void*)&crt__time64},
    {"_vsnprintf", (void*)&crt__vsnprintf_real},
    {"atoi", (void*)&crt_atoi},
    {"clock", (void*)&crt_clock},
    {"feof", (void*)&crt_feof},
    {"fflush", (void*)&crt_fflush},
    {"fprintf", (void*)&crt_fprintf},
    {"localeconv", (void*)&crt_localeconv},
    {"memchr", (void*)&crt_memchr},
    {"rand", (void*)&crt_rand},
    {"srand", (void*)&crt_srand},
    {"strcspn", (void*)&crt_strcspn},
    {"vfprintf", (void*)&crt_vfprintf},
    {"vsprintf", (void*)&crt_vsprintf},
    {"_filelength", (void*)&crt__filelength},
    {"_localtime64", (void*)&crt__localtime64},
    {"abs", (void*)&crt_abs},
    {"labs", (void*)&crt_labs},
    {"fopen", (void*)&crt_fopen},
    {"fclose", (void*)&crt_fclose},
    {"fread", (void*)&crt_fread},
    {"fwrite", (void*)&crt_fwrite},
    {"fseek", (void*)&crt_fseek},
    {"ftell", (void*)&crt_ftell},
    {"qsort", (void*)&crt_qsort},
    {"bsearch", (void*)&crt_bsearch},
    {"memmove", (void*)&crt_memmove},
    {"memmove_s", (void*)&crt_memmove_s},
    {"abort", (void*)&crt_abort},
    {"exit", (void*)&crt_exit},
    {"fmod", (void*)&crt_fmod},
    {"atan", (void*)&crt_atan},
    {"acos", (void*)&crt_acos},
    {"tan", (void*)&crt_tan},
    // run409 (Worms Crazy Golf MSVCR80 imports): x87 _CI* math intrinsics
    // forwarding to the msvcrt core impls; the other Worms names already
    // resolved, these bound as NAMED GAPs.
    {"_CIacos", (void*)&crt__CIacos},
    {"_CIasin", (void*)&crt__CIasin},
    {"_CIatan", (void*)&crt__CIatan},
    {"_CIatan2", (void*)&crt__CIatan2},
    {"_CIcos", (void*)&crt__CIcos},
    {"_CIexp", (void*)&crt__CIexp},
    {"_CIfmod", (void*)&crt__CIfmod},
    {"_CIlog", (void*)&crt__CIlog},
    {"_CIpow", (void*)&crt__CIpow},
    {"_CIsin", (void*)&crt__CIsin},
    {"_CIsqrt", (void*)&crt__CIsqrt},
    {"_itoa", (void*)&crt__itoa},
    {"_ltoa", (void*)&crt__ltoa},
    {"_gmtime64", (void*)&crt__gmtime64},
    {"asctime", (void*)&crt_asctime},
    {"tolower", (void*)&crt_tolower},
    {"toupper", (void*)&crt_toupper},
    {"_stricmp", (void*)&crt__stricmp},
    {"strtoul", (void*)&crt_strtoul},
    {"_stat64i32", (void*)&crt__stat64i32},
    {"_unlock", (void*)&crt_unlock},
    {"_lock", (void*)&crt_lock},
    {"_onexit", (void*)&crt__onexit},
    {"__dllonexit", (void*)&crt___dllonexit},
    {"strstr", (void*)&crt_strstr},
    {"_decode_pointer", (void*)&crt__decode_pointer},
    {"_encode_pointer", (void*)&crt__encode_pointer},
    {"_amsg_exit", (void*)&crt__amsg_exit},
    {"_wassert", (void*)&crt__wassert},
    {"_heapchk", (void*)&crt__heapchk},
    {"_beginthread", (void*)&crt__beginthread},
    {"_beginthreadex", (void*)&crt__beginthreadex},
    {"_except_handler3", (void*)&crt__except_handler3},
    {"getenv", (void*)&crt_getenv},
    {"_control87", (void*)&crt__controlfp},
    {"sscanf", (void*)&crt_sscanf},
    {"malloc", (void*)&crt_malloc},
    {"calloc", (void*)&crt_calloc},
    {"realloc", (void*)&crt_realloc},
    {"free", (void*)&crt_free},
    {"memcpy", (void*)&crt_memcpy},
    {"memset", (void*)&crt_memset},
    {"strlen", (void*)&crt_strlen},
    {"strcmp", (void*)&crt_strcmp},
    {"strcpy", (void*)&crt_strcpy},
    {"strcat", (void*)&crt_strcat},
    {"sprintf", (void*)&crt_sprintf},
    {"?terminate@@YAXXZ", (void*)&crt_vc10_terminate},
    {"?_set_se_translator@@YAP6AXIPAU_EXCEPTION_POINTERS@@@ZP6AXI0@Z@Z", (void*)&crt__set_se_translator},
    {"_invalid_parameter_noinfo", (void*)&crt_s3_invalid_parameter_noinfo},
    {"_encoded_null", (void*)&crt_s3_encoded_null},
    {"_malloc_crt", (void*)&crt_s3_malloc_crt},
    {"_calloc_crt", (void*)&crt_s3_calloc_crt},
    {"_lock", (void*)&crt_s3_lock},
    {"_unlock", (void*)&crt_s3_unlock},
    {"_crt_debugger_hook", (void*)&crt_s3_crt_debugger_hook},
    {"__clean_type_info_names_internal", (void*)&crt_s3_clean_type_info_names_internal},
    {"_adjust_fdiv", (void*)&g_crt_s3_adjust_fdiv},
    {"_except_handler4_common", (void*)&trt_crt_C_specific_handler},
    {"_setjmp3", (void*)&crt__setjmp},
    {"_initterm", (void*)&crt__initterm},
    {"_initterm_e", (void*)&crt__initterm_e},
    {"_amsg_exit", (void*)&crt__amsg_exit},
    {"__CppXcptFilter", (void*)&crt___CppXcptFilter},
    {"__dllonexit", (void*)&crt___dllonexit},
    {"_onexit", (void*)&crt__onexit},
    {"__crtSetUnhandledExceptionFilter",
     (void*)&crt___crtSetUnhandledExceptionFilter},
    {"_XcptFilter", (void*)&crt__XcptFilter},
    {"_invoke_watson", (void*)&crt__invoke_watson},
    {"exit", (void*)&crt_exit},
    {"getenv", (void*)&crt_getenv},
    {"strncmp", (void*)&crt_strncmp},
    {"qsort", (void*)&crt_qsort},
    {"bsearch", (void*)&crt_bsearch},
    {"memmove", (void*)&crt_memmove},
    {"longjmp", (void*)&crt_longjmp},
    {"fputs", (void*)&crt_fputs},
    {"strchr", (void*)&crt_strchr},
    {"isprint", (void*)&crt_isprint},
    {"floor", (void*)&crt_floor},
    {"printf", (void*)&crt_s3_printf},
    {"strtod", (void*)&crt_s3_strtod},
    {"_wtoi", (void*)&crt_s3_wtoi},
    {"memcpy_s", (void*)&crt_s3_memcpy_s},
      // Lane 3 Wine POSIX/CRT forwarding
    {"_wopen", (void*)&crt__wopen},
    {"_sopen_s", (void*)&crt__sopen_s},
    {"_wsopen_s", (void*)&crt__wsopen_s},
    {"_chsize_s", (void*)&crt__chsize_s},
    {"_dup2", (void*)&crt__dup2},
    {"_pipe", (void*)&crt__pipe},
    {"_eof", (void*)&crt__eof},
    {"_commit", (void*)&crt__commit},
    {"_tell", (void*)&crt__tell},
    {"_locking", (void*)&crt__locking},
    {"_access_s", (void*)&crt__access_s},
    {"_waccess_s", (void*)&crt__waccess_s},
    {"_utime64", (void*)&crt__utime64},
    {"_wutime64", (void*)&crt__wutime64},
    {"_futime64", (void*)&crt__futime64},
    {"_splitpath_s", (void*)&crt__splitpath_s},
    {"_wsplitpath_s", (void*)&crt__wsplitpath_s},
    {"_wmakepath_s", (void*)&crt__wmakepath_s},
    {"_mktemp_s", (void*)&crt__mktemp_s},
    {"_popen", (void*)&crt__popen},
    {"_wpopen", (void*)&crt__wpopen},
    {"_pclose", (void*)&crt__pclose},
    {"_localtime64_s", (void*)&crt__localtime64_s},
    {"_gmtime64_s", (void*)&crt__gmtime64_s},
    {"_mkgmtime64", (void*)&crt__mkgmtime64},
    {"_ftime64_s", (void*)&crt__ftime64_s},
    {"_difftime64", (void*)&crt_difftime},
    {"_strftime_l", (void*)&crt__strftime_l},
    {"_get_timezone", (void*)&crt__get_timezone},
    {"_get_daylight", (void*)&crt__get_daylight},
    {"_stricmp_l", (void*)&crt__stricmp_l},
    {"_strnicmp_l", (void*)&crt__strnicmp_l},
    {"_strtod_l", (void*)&crt__strtod_l},
    {"_wcsicmp_l", (void*)&crt__wcsicmp_l},
    {"cbrt", (void*)&crt_cbrt},
    {"expm1", (void*)&crt_expm1},
    {"log1p", (void*)&crt_log1p},
    {"fma", (void*)&crt_fma},
    {"fmax", (void*)&crt_fmax},
    {"fmin", (void*)&crt_fmin},
    {"copysign", (void*)&crt_copysign},
    {"nextafter", (void*)&crt_nextafter},
    {"hypot", (void*)&crt_hypot},
    {"_fpclassf", (void*)&crt__fpclassf},
    // run390 (GTA Vice City Nextgen MSVCR80 imports): the VS2005 CRT
    // startup surface, all forwarding to the one msvcrt core.
    {"??2@YAPAXI@Z", (void*)&crt_malloc},
    {"??3@YAXPAX@Z", (void*)&crt_free},
    {"__p__commode", (void*)&crt___p__commode},
    {"__p__fmode", (void*)&crt___p__fmode},
    {"__set_app_type", (void*)&crt___set_app_type},
    {"__setusermatherr", (void*)&crt___setusermatherr},
    {"__wgetmainargs", (void*)&crt___wgetmainargs},
    {"_cexit", (void*)&crt__cexit},
      {"_c_exit", (void*)&crt__c_exit},
    {"_configthreadlocale", (void*)&crt__configthreadlocale},
    {"_controlfp_s", (void*)&crt__controlfp_s},
    {"_exit", (void*)&crt__exit},
    {"_wcmdln", (void*)&g_msvcrt_wcmdln},
};
  trt_module_register("msvcr80.dll", TRT_ROUTE_BUILTIN, k_vc80_fns,
                      (int)(sizeof(k_vc80_fns) / sizeof(k_vc80_fns[0])));
  // Wine forwarder pattern: msvcr120.dll forwards to the one msvcrt core.
  static const trt_named_fn k_vc12_fns[] = {
    {"_initterm", (void*)&crt__initterm},
    {"_initterm_e", (void*)&crt__initterm_e},
    {"??2@YAPEAX_K@Z", (void*)&crt_malloc},  // operator new(size_t)
    {"_byteswap_ushort", (void*)&trt_crt_byteswap16},
    {"_byteswap_ulong", (void*)&trt_crt_byteswap32},
    {"_byteswap_uint64", (void*)&trt_crt_byteswap64},
    {"_rotl", (void*)&trt_crt_rotl32},
    {"_rotr", (void*)&trt_crt_rotr32},
    {"_lrotl", (void*)&trt_crt_rotl32},
    {"_lrotr", (void*)&trt_crt_rotr32},
    {"_rotl64", (void*)&trt_crt_rotl64},
    {"_rotr64", (void*)&trt_crt_rotr64},
    {"clearerr", (void*)&crt_clearerr},
    {"ferror", (void*)&crt_ferror},
    {"fopen_s", (void*)&crt_fopen_s},
    {"fread", (void*)&crt_fread},
    {"ftell", (void*)&crt_ftell},
    {"fwrite", (void*)&crt_fwrite},
    {"__iob_func", (void*)&crt___iob_func},
    {"fclose", (void*)&crt_fclose},
    {"feof", (void*)&crt_feof},
    {"fflush", (void*)&crt_fflush},
    {"fgetc", (void*)&crt_fgetc},
    {"fopen", (void*)&crt_fopen},
    {"fseek", (void*)&crt_fseek},
    {"_vsnprintf_s", (void*)&crt__vsnprintf_s},
    {"strcpy_s", (void*)&crt_strcpy_s},
    {"strncpy_s", (void*)&crt_strncpy_s},
    {"wcsncpy_s", (void*)&crt_wcsncpy_s},
    {"_amsg_exit", (void*)&crt__amsg_exit},
    {"_errno", (void*)&crt__errno},
    {"atof", (void*)&crt_atof},
    {"floor", (void*)&crt_floor},
    {"ldexp", (void*)&crt_ldexp},
    {"memchr", (void*)&crt_memchr},
    {"rand", (void*)&crt_rand},
    {"srand", (void*)&crt_srand},
    {"toupper", (void*)&crt_toupper},
    {"??1type_info@@UAE@XZ", (void*)&crt__type_info_dtor},
    {"?_type_info_dtor_internal_method@type_info@@QEAAXXZ", (void*)&crt__type_info_dtor},
    {"__CppXcptFilter", (void*)&crt___CppXcptFilter},
    {"__dllonexit", (void*)&crt___dllonexit},
    {"__crtGetShowWindowMode", (void*)&crt___crtGetShowWindowMode},
    {"__crtSetUnhandledExceptionFilter",
     (void*)&crt___crtSetUnhandledExceptionFilter},
    {"_XcptFilter", (void*)&crt__XcptFilter},
    {"_invoke_watson", (void*)&crt__invoke_watson},
    {"_calloc_crt", (void*)&crt_s3_calloc_crt},
    {"_malloc_crt", (void*)&crt_s3_malloc_crt},
    {"__crtUnhandledException", (void*)&crt_s3_crtUnhandledException},
    {"__crtTerminateProcess", (void*)&crt_s3_crtTerminateProcess},
    {"_wtoi", (void*)&crt_s3_wtoi},
    {"_wtoll", (void*)&crt_s3_wtoll},
    {"_gmtime64_s", (void*)&crt_s3_gmtime64_s},
    {"_set_invalid_parameter_handler", (void*)&crt_s3_set_invalid_parameter_handler},
    {"_set_abort_behavior", (void*)&crt_s3_set_abort_behavior},
    {"_invalid_parameter_noinfo", (void*)&crt_s3_invalid_parameter_noinfo},
    {"?_set_new_mode@@YAHH@Z", (void*)&crt_s3_set_new_mode},
    {"?_set_new_handler@@YAP6AHI@ZP6AHI@Z@Z", (void*)&crt__set_new_handler},
    {"??_V@YAXPAX@Z", (void*)&crt_free},
    {"memcpy_s", (void*)&crt_s3_memcpy_s},
    {"memmove_s", (void*)&crt_memmove_s},
    {"wcscat_s", (void*)&crt_s3_wcscat_s},
    {"_itow", (void*)&crt_s3_itow},
    {"_itow_s", (void*)&crt_s3_itow_s},
    {"_ltow", (void*)&crt_s3_itow},
    {"_ultow", (void*)&crt_s3_ultow},
    {"wcstok", (void*)&crt_s3_wcstok},
    {"strtok", (void*)&crt_s3_strtok},
    {"_wcsupr", (void*)&crt_s3_wcsupr},
    {"_wcsupr_s", (void*)&crt_s3_wcsupr_s},
    {"_wcslwr_s", (void*)&crt_s3_wcslwr_s},
    {"_strupr", (void*)&crt_s3_strupr},
    {"_strupr_s", (void*)&crt_s3_strupr_s},
    {"printf", (void*)&crt_s3_printf},
    {"strtod", (void*)&crt_s3_strtod},
    {"_encode_pointer", (void*)&crt__encode_pointer},
    {"_decode_pointer", (void*)&crt__decode_pointer},
    {"_encoded_null", (void*)&crt_s3_encoded_null},
    {"_lock", (void*)&crt_s3_lock},
    {"_unlock", (void*)&crt_s3_unlock},
    {"_except_handler4_common", (void*)&trt_crt_C_specific_handler},
    {"_setjmp3", (void*)&crt__setjmp},
      // Lane 3 Wine POSIX/CRT forwarding
    {"_wopen", (void*)&crt__wopen},
    {"_sopen_s", (void*)&crt__sopen_s},
    {"_wsopen_s", (void*)&crt__wsopen_s},
    {"_chsize_s", (void*)&crt__chsize_s},
    {"_dup2", (void*)&crt__dup2},
    {"_pipe", (void*)&crt__pipe},
    {"_eof", (void*)&crt__eof},
    {"_commit", (void*)&crt__commit},
    {"_tell", (void*)&crt__tell},
    {"_locking", (void*)&crt__locking},
    {"_access_s", (void*)&crt__access_s},
    {"_waccess_s", (void*)&crt__waccess_s},
    {"_utime64", (void*)&crt__utime64},
    {"_wutime64", (void*)&crt__wutime64},
    {"_futime64", (void*)&crt__futime64},
    {"_splitpath_s", (void*)&crt__splitpath_s},
    {"_wsplitpath_s", (void*)&crt__wsplitpath_s},
    {"_wmakepath_s", (void*)&crt__wmakepath_s},
    {"_mktemp_s", (void*)&crt__mktemp_s},
    {"_popen", (void*)&crt__popen},
    {"_wpopen", (void*)&crt__wpopen},
    {"_pclose", (void*)&crt__pclose},
    {"_localtime64_s", (void*)&crt__localtime64_s},
    {"_mkgmtime64", (void*)&crt__mkgmtime64},
    {"_ftime64_s", (void*)&crt__ftime64_s},
    {"_difftime64", (void*)&crt_difftime},
    {"_strftime_l", (void*)&crt__strftime_l},
    {"_get_timezone", (void*)&crt__get_timezone},
    {"_get_daylight", (void*)&crt__get_daylight},
    {"_stricmp_l", (void*)&crt__stricmp_l},
    {"_strnicmp_l", (void*)&crt__strnicmp_l},
    {"_strtod_l", (void*)&crt__strtod_l},
    {"_wcsicmp_l", (void*)&crt__wcsicmp_l},
    {"cbrt", (void*)&crt_cbrt},
    {"expm1", (void*)&crt_expm1},
    {"log1p", (void*)&crt_log1p},
    {"fma", (void*)&crt_fma},
    {"fmax", (void*)&crt_fmax},
    {"fmin", (void*)&crt_fmin},
    {"copysign", (void*)&crt_copysign},
    {"nextafter", (void*)&crt_nextafter},
    {"hypot", (void*)&crt_hypot},
    {"_fpclassf", (void*)&crt__fpclassf},
};
  trt_module_register("msvcr120.dll", TRT_ROUTE_BUILTIN, k_vc12_fns,
                      (int)(sizeof(k_vc12_fns) / sizeof(k_vc12_fns[0])));
  // Sweep #3: register msvcr90.dll (gd_data / GeometryDash.exe), msvcr110.dll,
  // msvcr71.dll, and msvcr70.dll forwarding to the shared legacy CRT core.
  for (const char* legacy_crt_dll : {"msvcr90.dll", "msvcr110.dll", "msvcr71.dll", "msvcr70.dll"}) {
    trt_module_register(legacy_crt_dll, TRT_ROUTE_BUILTIN, k_vc80_fns,
                        (int)(sizeof(k_vc80_fns) / sizeof(k_vc80_fns[0])));
  }
  return 0;
}

static int TRT_GUEST_ABI crt__purecall(void) {
  trt_core_log("vcruntime140: _purecall invoked");
  return 0;
}

static int TRT_GUEST_ABI crt___std_type_info_compare(const void* lhs,
                                                     const void* rhs) {
  if (lhs == rhs) return 0;
  if (!lhs) return -1;
  if (!rhs) return 1;
  const char* a = static_cast<const char*>(lhs) + sizeof(void*) + 1;
  const char* b = static_cast<const char*>(rhs) + sizeof(void*) + 1;
  return strcmp(a, b);
}

static void TRT_GUEST_ABI crt___std_type_info_destroy_list(void* root) {
  (void)root;
}

static void TRT_GUEST_ABI crt__CxxThrowException(void* obj, const void* info) {
  (void)obj; (void)info;
  trt_core_log("vcruntime140: _CxxThrowException fallback reached without host EH");
}

static void TRT_GUEST_ABI vcrt_telemetry_noop() {}

static int TRT_GUEST_ABI crt___C_specific_handler(void* rec, void* frame,
                                                  void* ctx, void* disp) {
  (void)rec; (void)frame; (void)ctx; (void)disp;
  return 0;  // ExceptionContinueSearch
}
// Shared CRT core wrapper (see trt_crt_core.inc): delegates to the bridge's
// existing handler. Defined here — right after the handler — because a
// forward declaration above the #include created a duplicate overload.
extern "C" i32 TRT_GUEST_ABI trt_crt_C_specific_handler(void* rec, void* frame,
                                                        void* ctx, void* disp) {
  return crt___C_specific_handler(rec, frame, ctx, disp);
}

static void TRT_GUEST_ABI crt___std_terminate(void) {
  trt_core_log("vcruntime140: __std_terminate() invoked");
  crt_abort();
}

// VC14 exception data is a pointer followed by a one-byte ownership flag.
// The caller provides the destination record (Wine msvcrt/except.c, 42c95e676ec8).
struct crt_exception_message {
  char* what;
  u8 owned;
};

static void TRT_GUEST_ABI crt___std_exception_copy(const crt_exception_message* src,
                                                  crt_exception_message* dst) {
  const bool owns = src->owned && src->what;
  dst->what = owns ? crt__strdup(src->what) : src->what;
  dst->owned = owns;
}

static void TRT_GUEST_ABI crt___std_exception_destroy(crt_exception_message* message) {
  if (message->owned) crt_free(message->what);
  message->what = nullptr;
  message->owned = 0;
}

static const char* TRT_GUEST_ABI crt___std_type_info_name(
    const void* type_info) {
  return type_info ? (const char*)type_info + 8 : nullptr;
}

// Wine msvcrt/cpp.c (42c95e676ec8): hash the full name after its prefix.
template<class UInt>
static UInt crt_type_hash(const char* name, UInt hash, UInt prime) {
  for (; *name; ++name) {
    hash ^= static_cast<UInt>(static_cast<signed char>(*name));
    hash *= prime;
  }
  return hash;
}

extern "C" u32 trt_crt_type_hash32(const char* name) {
  return crt_type_hash<u32>(name, 0x811c9dc5u, 0x01000193u);
}

static u64 TRT_GUEST_ABI crt___std_type_info_hash(const void* type_info) {
  if (!type_info) return 0;
  const char* name = static_cast<const char*>(type_info) + sizeof(void*) + 1;
  const u64 hash = crt_type_hash<u64>(name, 0xcbf29ce484222325ull, 0x100000001b3ull);
  return hash ^ (hash >> 32);
}

static void* TRT_GUEST_ABI crt___current_exception(void) {
  return nullptr;
}

static void* TRT_GUEST_ABI crt___current_exception_context(void) {
  return nullptr;
}

// Forward: __DestructExceptionObject is defined below the registration
// tables, next to pe64_destruct_exception_object() (same pattern as
// crt__purecall above).
static void TRT_GUEST_ABI crt___DestructExceptionObject(u64 rec_va);
// Forward: __RTDynamicCast is defined next to it.
static void* TRT_GUEST_ABI crt___RTDynamicCast(void* inptr, i32 vf_delta, void* src_type,
                                               void* target_type, i32 is_reference);

extern "C" int trt_bridge_register_vcruntime_fallback(void) {
  static const trt_named_fn k_vcr_fns[] = {
      {"__telemetry_main_invoke_trigger", (void*)&vcrt_telemetry_noop},
      {"__telemetry_main_return_trigger", (void*)&vcrt_telemetry_noop},
      {"memcpy", (void*)&crt_memcpy},
      {"memmove", (void*)&crt_memmove},
      {"memset", (void*)&crt_memset},
      {"memcmp", (void*)&crt_memcmp},
      {"memchr", (void*)&crt_memchr},
      {"strchr", (void*)&crt_strchr},
      {"strrchr", (void*)&crt_strrchr},
      {"strstr", (void*)&crt_strstr},
      {"wcschr", (void*)&crt_wcschr},
      {"wcsrchr", (void*)&crt_wcsrchr},
      {"wcsstr", (void*)&crt_wcsstr},
      {"_setjmp", (void*)&crt__setjmp},
      {"longjmp", (void*)&crt_longjmp},
      {"_purecall", (void*)&crt__purecall},
      {"__intrinsic_setjmp", (void*)&crt__setjmp},
      {"_set_purecall_handler", (void*)&crt_set_purecall_handler},
      {"set_unexpected", (void*)&crt_set_unexpected_handler},
      {"__std_type_info_compare", (void*)&crt___std_type_info_compare},
      {"__std_type_info_destroy_list", (void*)&crt___std_type_info_destroy_list},
      {"_CxxThrowException", (void*)&crt__CxxThrowException},
      {"__C_specific_handler", (void*)&crt___C_specific_handler},
      // Blasphemous #18: real C++ personality (was the ContinueSearch
      // stub; __CxxFrameHandler3 was absent entirely). See
      // bridge_kernel32.cpp trt_CxxFrameHandler3/4.
      {"__CxxFrameHandler3", (void*)&trt_CxxFrameHandler3},
      {"__CxxFrameHandler4", (void*)&trt_CxxFrameHandler4},
      // Balatro 0.2.46.0: lua51.dll throws during startup and the C++ EH
      // cleanup calls this; without it the import dangles and the guest
      // faults 0xc0000005 at lua51.dll+0x55ec0 before the first present.
      {"__DestructExceptionObject", (void*)&crt___DestructExceptionObject},
      {"__RTDynamicCast", (void*)&crt___RTDynamicCast},
      {"__std_terminate", (void*)&crt___std_terminate},
      {"__std_exception_copy", (void*)&crt___std_exception_copy},
      {"__std_exception_destroy", (void*)&crt___std_exception_destroy},
      {"__std_type_info_name", (void*)&crt___std_type_info_name},
      {"__std_type_info_hash", (void*)&crt___std_type_info_hash},
      {"__current_exception", (void*)&crt___current_exception},
      {"__current_exception_context", (void*)&crt___current_exception_context},
  };
  const int n = (int)(sizeof(k_vcr_fns) / sizeof(k_vcr_fns[0]));
  trt_module_register("vcruntime140.dll", TRT_ROUTE_SYSTEM, k_vcr_fns, n);
  trt_module_register("vcruntime140_app.dll", TRT_ROUTE_SYSTEM, k_vcr_fns, n);
  trt_module_register("vcruntime140_1.dll", TRT_ROUTE_SYSTEM, k_vcr_fns, n);
  trt_module_register("vcruntime140_1_app.dll", TRT_ROUTE_SYSTEM, k_vcr_fns, n);
  return 0;
}

// Shared Wine-ported msvcp140 iostream/locale/MP core (Wine dlls/msvcp90 @ 42c95e676ec8).
#include "trt_msvcp140_core.inc"

namespace {

// PE64 host memory accessors & budgeted allocator for trt_msvcp140_env.
u64 pe64_read_ptr(void*, u64 va) {
  if (!va) return 0;
  u64 v = 0;
  memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(va)), sizeof(v));
  return v;
}
void pe64_write_ptr(void*, u64 va, u64 val) {
  if (!va) return;
  memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(va)), &val, sizeof(val));
}
i32 pe64_read_i32(void*, u64 va) {
  if (!va) return 0;
  i32 v = 0;
  memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(va)), sizeof(v));
  return v;
}
void pe64_write_i32(void*, u64 va, i32 val) {
  if (!va) return;
  memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(va)), &val, sizeof(val));
}
i64 pe64_read_i64(void*, u64 va) {
  if (!va) return 0;
  i64 v = 0;
  memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(va)), sizeof(v));
  return v;
}
void pe64_write_i64(void*, u64 va, i64 val) {
  if (!va) return;
  memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(va)), &val, sizeof(val));
}
u16 pe64_read_u16(void*, u64 va) {
  if (!va) return 0;
  u16 v = 0;
  memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(va)), sizeof(v));
  return v;
}
void pe64_write_u16(void*, u64 va, u16 val) {
  if (!va) return;
  memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(va)), &val, sizeof(val));
}
u8 pe64_read_u8(void*, u64 va) {
  if (!va) return 0;
  return *reinterpret_cast<const u8*>(static_cast<uintptr_t>(va));
}
void pe64_write_u8(void*, u64 va, u8 val) {
  if (!va) return;
  *reinterpret_cast<u8*>(static_cast<uintptr_t>(va)) = val;
}
void* pe64_host_ptr(void*, u64 va, size_t) {
  return va ? reinterpret_cast<void*>(static_cast<uintptr_t>(va)) : nullptr;
}
u64 pe64_alloc(void*, size_t bytes) {
  void* p = crt_malloc(bytes ? static_cast<u64>(bytes) : 1ULL);
  if (p && bytes) memset(p, 0, bytes);
  return static_cast<u64>(reinterpret_cast<uintptr_t>(p));
}
void pe64_free(void*, u64 va) {
  if (va) crt_free(reinterpret_cast<void*>(static_cast<uintptr_t>(va)));
}

// Host recursive mutex & condvar tables keyed by guest VA (PE64 has no _Mtx_* in
// k_msvcp140_fns; PE32 shares x86_crt_state::guest_mtx / guest_msvcp_cnd).
std::mutex g_pe64_msvcp_mtx_guard;
std::unordered_map<u64, std::shared_ptr<std::recursive_mutex>> g_pe64_msvcp_mtx;
trt_msvcp_cnd_table g_pe64_msvcp_cnd;
// run53 (Spider-Man): _Mtx_current_owns needs the owning guest thread id and
// recursion depth per key. std::recursive_mutex does not expose ownership, so
// the table tracks it alongside the mutex. _Cnd_wait releases/reacquires the
// mutex through pe64_mtx_lock/unlock, so the counts stay exact there too.
std::unordered_map<u64, std::pair<u64, int>> g_pe64_msvcp_mtx_owner;  // key -> {guest tid, depth}

void pe64_mtx_lock(void*, u64 key_va) {
  if (!key_va) return;
  const u64 me = trt_GetCurrentThreadId();
  std::shared_ptr<std::recursive_mutex> m;
  {
    std::lock_guard<std::mutex> lk(g_pe64_msvcp_mtx_guard);
    auto& sp = g_pe64_msvcp_mtx[key_va];
    if (!sp) sp = std::make_shared<std::recursive_mutex>();
    m = sp;
  }
  m->lock();
  {
    // We hold the mutex now, so no other thread can own it: a zero depth
    // means a fresh acquire, a nonzero depth means our own recursion.
    std::lock_guard<std::mutex> lk(g_pe64_msvcp_mtx_guard);
    auto& o = g_pe64_msvcp_mtx_owner[key_va];
    if (o.second == 0) {
      o.first = me;
      o.second = 1;
    } else {
      ++o.second;
    }
  }
}
void pe64_mtx_unlock(void*, u64 key_va) {
  if (!key_va) return;
  const u64 me = trt_GetCurrentThreadId();
  std::shared_ptr<std::recursive_mutex> m;
  {
    std::lock_guard<std::mutex> lk(g_pe64_msvcp_mtx_guard);
    auto it = g_pe64_msvcp_mtx.find(key_va);
    if (it == g_pe64_msvcp_mtx.end()) return;
    m = it->second;
  }
  m->unlock();
  {
    std::lock_guard<std::mutex> lk(g_pe64_msvcp_mtx_guard);
    auto it = g_pe64_msvcp_mtx_owner.find(key_va);
    if (it != g_pe64_msvcp_mtx_owner.end() && it->second.second > 0 &&
        it->second.first == me) {
      if (--it->second.second == 0) it->second.first = 0;
    }
  }
}
void pe64_mtx_destroy(void*, u64 key_va) {
  if (!key_va) return;
  std::lock_guard<std::mutex> lk(g_pe64_msvcp_mtx_guard);
  g_pe64_msvcp_mtx.erase(key_va);
  g_pe64_msvcp_mtx_owner.erase(key_va);
}

// run53: _Mtx_current_owns — nonzero iff the calling guest thread owns the key.
int pe64_mtx_current_owns(void*, u64 key_va) {
  if (!key_va) return 0;
  const u64 me = trt_GetCurrentThreadId();
  std::lock_guard<std::mutex> lk(g_pe64_msvcp_mtx_guard);
  auto it = g_pe64_msvcp_mtx_owner.find(key_va);
  return (it != g_pe64_msvcp_mtx_owner.end() && it->second.second > 0 &&
          it->second.first == me)
             ? 1
             : 0;
}
std::shared_ptr<std::recursive_mutex> pe64_mtx_find(void*, u64 key_va) {
  if (!key_va) return nullptr;
  std::lock_guard<std::mutex> lk(g_pe64_msvcp_mtx_guard);
  auto it = g_pe64_msvcp_mtx.find(key_va);
  return it == g_pe64_msvcp_mtx.end() ? nullptr : it->second;
}

// Minimal MSVC std::exception-compatible payload + ThrowInfo for _CxxThrowException.
struct pe64_std_exception_obj {
  const void* vtable;
  const char* what;
  u8 do_free;
  u8 pad[7];
};
struct pe64_cxx_throw_info {
  u32 attributes;
  i32 pmfn_unwind;
  i32 pforward_compat;
  i32 pcatchable_type_array;
};

void pe64_throw_cxx(const char* msg, bool reraise) {
  typedef void(TRT_GUEST_ABI * pfn_cxx_throw)(void*, const void*);
  void* resolved = trt_resolve_module(nullptr, "vcruntime140.dll", "_CxxThrowException", 0);
  pfn_cxx_throw throw_fn = resolved ? reinterpret_cast<pfn_cxx_throw>(resolved)
                                    : &crt__CxxThrowException;
  if (reraise) {
    throw_fn(nullptr, nullptr);
    return;
  }
  static const pe64_cxx_throw_info k_empty_throw_info = {0, 0, 0, 0};
  pe64_std_exception_obj exc{};
  exc.what = msg ? msg : "";
  exc.do_free = 0;
  throw_fn(&exc, &k_empty_throw_info);
}

void pe64_throw_failure(void*, const char* msg, bool reraise) {
  char buf[256];
  snprintf(buf, sizeof(buf), "msvcp140: ios_base::failure(%s)",
           reraise ? "reraise" : (msg ? msg : ""));
  trt_core_log(buf);
  pe64_throw_cxx(msg, reraise);
}

void pe64_call_ios_pfunc(void*, u64 fn_va, u64 ios_base_va) {
  if (!fn_va || !ios_base_va) return;
  typedef void*(TRT_GUEST_ABI * pfn_ios_manip)(void*);
  reinterpret_cast<pfn_ios_manip>(static_cast<uintptr_t>(fn_va))(
      reinterpret_cast<void*>(static_cast<uintptr_t>(ios_base_va)));
}

// Forward declarations for vtable synthesis and vcall dispatch.
trt_msvcp140_env make_pe64_msvcp_env(u32 ver = 140);
extern const void* const g_pe64_vtable_sb[15];
extern const void* const g_pe64_vtable_ios[1];
extern const void* const g_pe64_vtable_istream[1];
extern const void* const g_pe64_vtable_ostream[1];
extern const void* const g_pe64_vtable_iostream[1];
extern const void* const g_pe64_vtable_codecvt_base[6];
extern const void* const g_pe64_vtable_codecvt_wchar[10];
extern const void* const g_pe64_vtable_codecvt_char[10];
extern const void* const g_pe64_vtable_locimp[3];
extern const void* const g_pe64_vtable_cout_sb[15];
extern const void* const g_pe64_vtable_cerr_sb[15];

// Virtual-base displacement tables (Wine dlls/msvcp90/ios.c:408-450 @ _MSVCP_VER=140).
const i32 g_pe64_vbtable_istream[2] = {0, 24};
const i32 g_pe64_vbtable_ostream[2] = {0, 16};
const i32 g_pe64_vbtable_iostream1[2] = {0, 32};
const i32 g_pe64_vbtable_iostream2[2] = {0, 16};

u64 pe64_sb_override_slot(u64 sb_va, size_t slot_idx) {
  if (!sb_va) return 0;
  const u64 vptr = pe64_read_ptr(nullptr, sb_va);
  if (!vptr || vptr == reinterpret_cast<uintptr_t>(g_pe64_vtable_sb)) return 0;
  const u64 slot_va = pe64_read_ptr(nullptr, vptr + slot_idx * sizeof(void*));
  if (!slot_va || slot_va == reinterpret_cast<uintptr_t>(g_pe64_vtable_sb[slot_idx]))
    return 0;
  return slot_va;
}

void pe64_vcall_sb_lock(void*, u64 sb_va) {
  if (const u64 fn = pe64_sb_override_slot(sb_va, 1)) {
    reinterpret_cast<void(TRT_GUEST_ABI*)(u64)>(static_cast<uintptr_t>(fn))(sb_va);
    return;
  }
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  trt_msvcp140_streambuf_lock(&env, sb_va);
}
void pe64_vcall_sb_unlock(void*, u64 sb_va) {
  if (const u64 fn = pe64_sb_override_slot(sb_va, 2)) {
    reinterpret_cast<void(TRT_GUEST_ABI*)(u64)>(static_cast<uintptr_t>(fn))(sb_va);
    return;
  }
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  trt_msvcp140_streambuf_unlock(&env, sb_va);
}
i32 pe64_vcall_sb_overflow(void*, u64 sb_va, i32 ch) {
  if (const u64 fn = pe64_sb_override_slot(sb_va, 3)) {
    return reinterpret_cast<i32(TRT_GUEST_ABI*)(u64, i32)>(static_cast<uintptr_t>(fn))(sb_va, ch);
  }
  return -1;
}
i32 pe64_vcall_sb_pbackfail(void*, u64 sb_va, i32 ch) {
  if (const u64 fn = pe64_sb_override_slot(sb_va, 4)) {
    return reinterpret_cast<i32(TRT_GUEST_ABI*)(u64, i32)>(static_cast<uintptr_t>(fn))(sb_va, ch);
  }
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_streambuf_pbackfail(&env, sb_va, ch);
}
i64 pe64_vcall_sb_showmanyc(void*, u64 sb_va) {
  if (const u64 fn = pe64_sb_override_slot(sb_va, 5)) {
    return reinterpret_cast<i64(TRT_GUEST_ABI*)(u64)>(static_cast<uintptr_t>(fn))(sb_va);
  }
  return 0;
}
i32 pe64_vcall_sb_underflow(void*, u64 sb_va) {
  if (const u64 fn = pe64_sb_override_slot(sb_va, 6)) {
    return reinterpret_cast<i32(TRT_GUEST_ABI*)(u64)>(static_cast<uintptr_t>(fn))(sb_va);
  }
  return -1;
}
i32 pe64_vcall_sb_uflow(void*, u64 sb_va) {
  if (const u64 fn = pe64_sb_override_slot(sb_va, 7)) {
    return reinterpret_cast<i32(TRT_GUEST_ABI*)(u64)>(static_cast<uintptr_t>(fn))(sb_va);
  }
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_streambuf_uflow(&env, sb_va);
}
i64 pe64_vcall_sb_xsgetn(void*, u64 sb_va, u64 dst_va, i64 count) {
  if (const u64 fn = pe64_sb_override_slot(sb_va, 8)) {
    return reinterpret_cast<i64(TRT_GUEST_ABI*)(u64, u64, i64)>(static_cast<uintptr_t>(fn))(
        sb_va, dst_va, count);
  }
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_streambuf_xsgetn(&env, sb_va, dst_va, count);
}
i64 pe64_vcall_sb_xsputn(void*, u64 sb_va, u64 src_va, i64 count) {
  if (const u64 fn = pe64_sb_override_slot(sb_va, 9)) {
    return reinterpret_cast<i64(TRT_GUEST_ABI*)(u64, u64, i64)>(static_cast<uintptr_t>(fn))(
        sb_va, src_va, count);
  }
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_streambuf_xsputn(&env, sb_va, src_va, count);
}
u64 pe64_vcall_sb_seekoff(void*, u64 sb_va, u64 ret_va, i64 off, i32 way, i32 mode) {
  if (const u64 fn = pe64_sb_override_slot(sb_va, 10)) {
    return reinterpret_cast<u64(TRT_GUEST_ABI*)(u64, u64, i64, i32, i32)>(
        static_cast<uintptr_t>(fn))(sb_va, ret_va, off, way, mode);
  }
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_streambuf_seekoff(&env, sb_va, ret_va, off, way, mode);
}
u64 pe64_vcall_sb_seekpos(void*, u64 sb_va, u64 ret_va, u64 pos_va, i32 mode) {
  if (const u64 fn = pe64_sb_override_slot(sb_va, 11)) {
    return reinterpret_cast<u64(TRT_GUEST_ABI*)(u64, u64, u64, i32)>(
        static_cast<uintptr_t>(fn))(sb_va, ret_va, pos_va, mode);
  }
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_streambuf_seekpos(&env, sb_va, ret_va, pos_va, mode);
}
u64 pe64_vcall_sb_setbuf(void*, u64 sb_va, u64 buf_va, i64 count) {
  if (const u64 fn = pe64_sb_override_slot(sb_va, 12)) {
    return reinterpret_cast<u64(TRT_GUEST_ABI*)(u64, u64, i64)>(static_cast<uintptr_t>(fn))(
        sb_va, buf_va, count);
  }
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_streambuf_setbuf(&env, sb_va, buf_va, count);
}
i32 pe64_vcall_sb_sync(void*, u64 sb_va) {
  if (const u64 fn = pe64_sb_override_slot(sb_va, 13)) {
    return reinterpret_cast<i32(TRT_GUEST_ABI*)(u64)>(static_cast<uintptr_t>(fn))(sb_va);
  }
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_streambuf_sync(&env, sb_va);
}
void pe64_vcall_sb_imbue(void*, u64 sb_va, u64 loc_va) {
  if (const u64 fn = pe64_sb_override_slot(sb_va, 14)) {
    reinterpret_cast<void(TRT_GUEST_ABI*)(u64, u64)>(static_cast<uintptr_t>(fn))(sb_va, loc_va);
    return;
  }
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  trt_msvcp140_streambuf_imbue(&env, sb_va, loc_va);
}

trt_msvcp140_env make_pe64_msvcp_env(u32 ver) {
  trt_msvcp140_env env{};
  env.user = nullptr;
  env.is_64 = true;
  env.ptr_size = 8;
  env.msvcp_ver = ver;
  env.read_ptr = &pe64_read_ptr;
  env.write_ptr = &pe64_write_ptr;
  env.read_i32 = &pe64_read_i32;
  env.write_i32 = &pe64_write_i32;
  env.read_i64 = &pe64_read_i64;
  env.write_i64 = &pe64_write_i64;
  env.read_u16 = &pe64_read_u16;
  env.write_u16 = &pe64_write_u16;
  env.read_u8 = &pe64_read_u8;
  env.write_u8 = &pe64_write_u8;
  env.host_ptr = &pe64_host_ptr;
  env.alloc = &pe64_alloc;
  env.free_mem = &pe64_free;
  env.mtx_lock = &pe64_mtx_lock;
  env.mtx_unlock = &pe64_mtx_unlock;
  env.mtx_destroy = &pe64_mtx_destroy;
  env.vcall_sb_lock = &pe64_vcall_sb_lock;
  env.vcall_sb_unlock = &pe64_vcall_sb_unlock;
  env.vcall_sb_overflow = &pe64_vcall_sb_overflow;
  env.vcall_sb_pbackfail = &pe64_vcall_sb_pbackfail;
  env.vcall_sb_showmanyc = &pe64_vcall_sb_showmanyc;
  env.vcall_sb_underflow = &pe64_vcall_sb_underflow;
  env.vcall_sb_uflow = &pe64_vcall_sb_uflow;
  env.vcall_sb_xsgetn = &pe64_vcall_sb_xsgetn;
  env.vcall_sb_xsputn = &pe64_vcall_sb_xsputn;
  env.vcall_sb_seekoff = &pe64_vcall_sb_seekoff;
  env.vcall_sb_seekpos = &pe64_vcall_sb_seekpos;
  env.vcall_sb_setbuf = &pe64_vcall_sb_setbuf;
  env.vcall_sb_sync = &pe64_vcall_sb_sync;
  env.vcall_sb_imbue = &pe64_vcall_sb_imbue;
  env.call_ios_pfunc = &pe64_call_ios_pfunc;
  env.throw_failure = &pe64_throw_failure;
  env.vtable_sb = reinterpret_cast<uintptr_t>(g_pe64_vtable_sb);
  env.vtable_ios = reinterpret_cast<uintptr_t>(g_pe64_vtable_ios);
  env.vtable_istream = reinterpret_cast<uintptr_t>(g_pe64_vtable_istream);
  env.vtable_ostream = reinterpret_cast<uintptr_t>(g_pe64_vtable_ostream);
  env.vtable_iostream = reinterpret_cast<uintptr_t>(g_pe64_vtable_iostream);
  env.vtable_codecvt_base = reinterpret_cast<uintptr_t>(g_pe64_vtable_codecvt_base);
  env.vtable_codecvt_wchar = reinterpret_cast<uintptr_t>(g_pe64_vtable_codecvt_wchar);
  env.vtable_codecvt_char = reinterpret_cast<uintptr_t>(g_pe64_vtable_codecvt_char);
  env.vtable_locimp = reinterpret_cast<uintptr_t>(g_pe64_vtable_locimp);
  env.vbtable_istream = reinterpret_cast<uintptr_t>(g_pe64_vbtable_istream);
  env.vbtable_ostream = reinterpret_cast<uintptr_t>(g_pe64_vbtable_ostream);
  env.vbtable_iostream1 = reinterpret_cast<uintptr_t>(g_pe64_vbtable_iostream1);
  env.vbtable_iostream2 = reinterpret_cast<uintptr_t>(g_pe64_vbtable_iostream2);
  return env;
}

inline u64 as_va(const void* p) { return static_cast<u64>(reinterpret_cast<uintptr_t>(p)); }
inline void* as_ptr(u64 va) { return reinterpret_cast<void*>(static_cast<uintptr_t>(va)); }

// ---- std::exception_ptr (Wine dlls/msvcrt/exception_ptr.c @ 42c95e676ec8) ---
// Win64 C++ exception records carry 4 parameters (CXX_USE_RVA): magic, object,
// ThrowInfo, image base. The guest passes the same record layout it would get
// from ucrtbase, so the helpers below work on the real guest structures.
extern "C" void* TRT_STDCALL trt_RtlPcToFileHeader(u64 pc, u64* base_out);
extern "C" i32 TRT_STDCALL trt_InterlockedIncrement(volatile i32* v);
extern "C" i32 TRT_STDCALL trt_InterlockedDecrement(volatile i32* v);

constexpr u32 kCxxExceptionCode = 0xe06d7363u;
constexpr u32 kCxxExceptionParams = 4;
constexpr u64 kCxxFrameMagicVc6 = 0x19930520ULL;
constexpr u32 kClassIsSimpleType = 1u;
constexpr u32 kClassHasVirtualBaseClass = 4u;
constexpr u32 kTypeFlagWinrt = 16u;

struct pe64_exception_record {
  u32 code;
  u32 flags;
  u64 record;
  u64 address;
  u32 num_params;
  u32 alignment;
  u64 info[15];
};
static_assert(sizeof(pe64_exception_record) == 152,
              "Win64 EXCEPTION_RECORD is 152 bytes");

// Wine dlls/msvcrt/cxx.h RVA layouts (CXX_USE_RVA on win64).
struct pe64_cxx_type_info {
  u32 flags;
  u32 type_info;
  i32 this_offset;
  i32 vbase_descr;
  i32 vbase_offset;
  u32 size;
  u32 copy_ctor;
};
struct pe64_cxx_type_info_table {
  u32 count;
  u32 info[5];
};
struct pe64_cxx_exception_type {
  u32 flags;
  u32 destructor;
  u32 custom_handler;
  u32 type_info_table;
};

// Wine dlls/msvcrt/cppexcept.h:259 (get_this_pointer @ 42c95e676ec8)
u64 pe64_get_this_pointer(const pe64_cxx_type_info& ti, u64 object_va) {
  if (!object_va) return 0;
  if (ti.vbase_descr >= 0) {
    const u64 vb_va = object_va + (u64)ti.vbase_descr;
    const u64 vbtable = pe64_read_ptr(nullptr, vb_va);
    if (vbtable) {
      const i32 disp = pe64_read_i32(nullptr, vbtable + (u64)ti.vbase_offset);
      object_va = vb_va + (u64)(i64)disp;
    }
  }
  return object_va + (u64)(i64)ti.this_offset;
}

// Wine dlls/msvcrt/cppexcept.h:248 (copy_exception @ 42c95e676ec8), catch_flags 0.
void pe64_copy_exception(u64 object_va, u64 dest_va, const pe64_cxx_type_info& ti,
                         u64 base) {
  if (!dest_va || !object_va) return;
  if (ti.flags & kClassIsSimpleType) {
    if (ti.size) memcpy(as_ptr(dest_va), as_ptr(object_va), ti.size);
    if (ti.size == sizeof(void*)) {
      pe64_write_ptr(nullptr, dest_va,
                     pe64_get_this_pointer(ti, pe64_read_ptr(nullptr, dest_va)));
    }
    return;
  }
  const u64 src_va = pe64_get_this_pointer(ti, object_va);
  if (ti.copy_ctor) {
    const u64 fn_va = base + (u64)ti.copy_ctor;
    if (ti.flags & kClassHasVirtualBaseClass) {
      typedef void(TRT_GUEST_ABI * copy_ctor_vb_fn)(void*, const void*, i32);
      reinterpret_cast<copy_ctor_vb_fn>(static_cast<uintptr_t>(fn_va))(
          as_ptr(dest_va), as_ptr(src_va), 1);
    } else {
      typedef void(TRT_GUEST_ABI * copy_ctor_fn)(void*, const void*);
      reinterpret_cast<copy_ctor_fn>(static_cast<uintptr_t>(fn_va))(
          as_ptr(dest_va), as_ptr(src_va));
    }
    return;
  }
  if (ti.size) memcpy(as_ptr(dest_va), as_ptr(src_va), ti.size);
}

// Wine dlls/msvcrt/except.c:961 (__DestructExceptionObject @ 42c95e676ec8)
void pe64_destruct_exception_object(const pe64_exception_record& rec) {
  if (rec.code != kCxxExceptionCode || rec.num_params != kCxxExceptionParams) return;
  const u64 type_va = rec.info[2];
  if (!type_va) return;
  pe64_cxx_exception_type et{};
  memcpy(&et, as_ptr(type_va), sizeof(et));
  if (et.destructor) {
    typedef void(TRT_GUEST_ABI * dtor_fn)(void*);
    reinterpret_cast<dtor_fn>(static_cast<uintptr_t>(rec.info[3] + (u64)et.destructor))(
        as_ptr(rec.info[1]));
    return;
  }
  if ((et.flags & kTypeFlagWinrt) && rec.info[1]) {
    const u64 unk = pe64_read_ptr(nullptr, rec.info[1]);
    const u64 vptr = unk ? pe64_read_ptr(nullptr, unk) : 0;
    const u64 release_va = vptr ? pe64_read_ptr(nullptr, vptr + 2u * sizeof(void*)) : 0;
    if (release_va) {
      typedef u64(TRT_GUEST_ABI * release_fn)(u64);
      reinterpret_cast<release_fn>(static_cast<uintptr_t>(release_va))(unk);
    }
  }
}

// Wine dlls/msvcrt/exception_ptr.c:66 (__ExceptionPtrDestroy @ 42c95e676ec8)
void pe64_exception_ptr_destroy(u64 ep_va) {
  if (!ep_va) return;
  const u64 rec_va = pe64_read_ptr(nullptr, ep_va);
  if (!rec_va) return;
  const u64 ref_va = pe64_read_ptr(nullptr, ep_va + sizeof(void*));
  if (ref_va) {
    const i32 left = trt_InterlockedDecrement(
        reinterpret_cast<volatile i32*>(static_cast<uintptr_t>(ref_va)));
    if (left > 0) return;
  }
  pe64_exception_record rec{};
  memcpy(&rec, as_ptr(rec_va), sizeof(rec));
  if (rec.code == kCxxExceptionCode) {
    pe64_destruct_exception_object(rec);
    if (rec.info[1]) crt_free(as_ptr(rec.info[1]));
  }
  crt_free(as_ptr(rec_va));
  if (ref_va) crt_free(as_ptr(ref_va));
}

}  // namespace

// vcruntime140!__DestructExceptionObject (Wine dlls/msvcrt/except.c:961).
// Guest passes the VA of an EXCEPTION_RECORD; we run the thrown object's
// destructor (or the WinRT release) for it and return. The record itself
// stays owned by the caller -- pe64_exception_ptr_destroy() frees it, this
// entry point frees nothing. Declared above k_vcr_fns so the table can
// name it.
static void TRT_GUEST_ABI crt___DestructExceptionObject(u64 rec_va) {
  if (!rec_va) return;
  pe64_exception_record rec;
  memcpy(&rec, as_ptr(rec_va), sizeof(rec));
  pe64_destruct_exception_object(rec);
}

// ---- vcruntime140!__RTDynamicCast (Wine dlls/msvcrt/cpp.c @ 42c95e676ec8) ----
// MSVC x64 RTTI (CompleteObjectLocator signature 1): the vtable pointer
// sits at the object, the COL pointer at vtable[-1], and the COL's
// pTypeDescriptor / pClassDescriptor / pSelf are 32-bit RVAs from the image
// base (imageBase = COL - pSelf). A signature-0 COL (absolute 64-bit
// pointers, the x86 shape) is accepted as a fallback. Same-type casts return
// the complete object; base casts return complete + mdisp; ambiguous targets
// (the same type at two different offsets) and unknown types return null,
// never a guessed pointer. Virtual bases (PMD pdisp != -1) cannot be
// resolved from mdisp alone and are skipped, not faked. The source type is
// verified against the hierarchy too: a SrcType that is neither the complete
// type nor one of its bases is not a valid cast. isReference casts also
// return null on failure (no guest bad_cast throw path exists here); the
// caller must check the result before dereferencing it.
static void* TRT_GUEST_ABI crt___RTDynamicCast(void* inptr, i32 vf_delta, void* src_type,
                                               void* target_type, i32 is_reference) {
  (void)is_reference;  // invalid casts return null (see the comment above)
  if (!inptr || !target_type) return nullptr;
  const u64 in_va = as_va(inptr);
  const u64 vft = pe64_read_ptr(nullptr, in_va);
  if (!vft) return nullptr;
  const u64 col_va = pe64_read_ptr(nullptr, vft - 8);
  if (!col_va) return nullptr;
  const u32 sig = (u32)pe64_read_i32(nullptr, col_va);
  const bool rva_form = (sig == 1);
  if (!rva_form && sig != 0) return nullptr;

  const i32 col_offset = pe64_read_i32(nullptr, col_va + 4);
  u64 td_va = 0, chd_va = 0, image_base = 0;
  if (rva_form) {
    const i32 pself = pe64_read_i32(nullptr, col_va + 20);
    image_base = col_va - (u64)(i64)pself;
    const i32 ptd = pe64_read_i32(nullptr, col_va + 12);
    const i32 pchd = pe64_read_i32(nullptr, col_va + 16);
    td_va = image_base + (u64)(i64)ptd;
    chd_va = image_base + (u64)(i64)pchd;
  } else {
    td_va = pe64_read_ptr(nullptr, col_va + 16);
    chd_va = pe64_read_ptr(nullptr, col_va + 24);
  }
  if (!td_va || !chd_va) return nullptr;
  const u64 complete_va = (u64)((i64)in_va - (i64)col_offset);

  // TypeDescriptor name at +16 (after pVFTable + spare, both 8-byte).
  auto read_td_name = [](u64 td) -> std::string {
    if (!td) return std::string();
    std::string s;
    for (int i = 0; i < 256; ++i) {
      const u8 c = (u8)pe64_read_u8(nullptr, td + 16 + (u64)i);
      if (!c) break;
      s.push_back((char)c);
    }
    return s;
  };
  auto td_matches = [&](u64 td, void* want) -> bool {
    if (!td || !want) return false;
    if (td == as_va(want)) return true;
    const std::string a = read_td_name(td);
    const std::string b = read_td_name(as_va(want));
    return !a.empty() && a == b;
  };

  // Same-type path: target is the complete type (pointer or name match).
  if (td_matches(td_va, target_type)) return as_ptr(complete_va);

  // Base-class path: walk the ClassHierarchyDescriptor's base array.
  // CHD: {sig u32@0, attributes u32@4, numBases u32@8, pBaseClassArray@12}
  // (RVA form: i32 RVA at +12; absolute form: u64 pointer at +16).
  const u32 num_bases = (u32)pe64_read_i32(nullptr, chd_va + 8);
  if (num_bases > 128) return nullptr;
  u64 base_array_va = 0;
  if (rva_form) {
    const i32 arr_rva = pe64_read_i32(nullptr, chd_va + 12);
    base_array_va = image_base + (u64)(i64)arr_rva;
  } else {
    base_array_va = pe64_read_ptr(nullptr, chd_va + 16);
  }
  if (!base_array_va) return nullptr;

  bool src_seen = src_type == nullptr || td_matches(td_va, src_type);
  i32 found_mdisp = 0;
  bool found = false;
  bool ambiguous = false;
  for (u32 i = 0; i < num_bases; ++i) {
    // BCD: {pTD@0, numContained@4, mdisp@8, pdisp@12, vdisp@16,
    // attributes@20, pCHD@24} (RVA form, 28 bytes; absolute form: pTD u64@0,
    // mdisp i32@12, pdisp i32@16, vdisp i32@20, pCHD u64@32, 40 bytes).
    u64 bcd_va = 0;
    if (rva_form) {
      const i32 bcd_rva = pe64_read_i32(nullptr, base_array_va + (u64)i * 4);
      bcd_va = image_base + (u64)(i64)bcd_rva;
    } else {
      bcd_va = pe64_read_ptr(nullptr, base_array_va + (u64)i * 8);
    }
    if (!bcd_va) continue;
    u64 base_td_va = 0;
    i32 mdisp = 0, pdisp = 0;
    if (rva_form) {
      const i32 ptd = pe64_read_i32(nullptr, bcd_va + 0);
      base_td_va = image_base + (u64)(i64)ptd;
      mdisp = pe64_read_i32(nullptr, bcd_va + 8);
      pdisp = pe64_read_i32(nullptr, bcd_va + 12);
    } else {
      base_td_va = pe64_read_ptr(nullptr, bcd_va + 0);
      mdisp = pe64_read_i32(nullptr, bcd_va + 12);
      pdisp = pe64_read_i32(nullptr, bcd_va + 16);
    }
    if (!src_seen && src_type && td_matches(base_td_va, src_type)) src_seen = true;
    if (!td_matches(base_td_va, target_type)) continue;
    // Virtual base: pdisp != -1 means the base sits behind a vbtable and
    // mdisp alone cannot find it -- skip rather than return a wrong pointer.
    if (pdisp != -1) continue;
    if (!found) {
      found = true;
      found_mdisp = mdisp;
    } else if (mdisp != found_mdisp) {
      ambiguous = true;
    }
  }
  if (src_type && !src_seen) return nullptr;
  if (!found || ambiguous) return nullptr;
  (void)vf_delta;  // the complete object already accounts for the vftable offset
  return as_ptr((u64)((i64)complete_va + (i64)found_mdisp));
}

// ---- Concurrency Runtime details (Wine dlls/concrt140/details.c @ 42c95e676ec8)
// The 15 MSVCP140.dll exports below are the last of the 48-symbol gap list
// NebulaD11.exe 0.2.45.0 could not resolve: the loader answered synthesized
// stubs and the guest faulted 0xc0000005 the first time it called one, at
// whichever of its five call sites (0x5b07b0, 0x5b0800, 0x33fe, 0xc96a0,
// 0x11f24e) ran first that launch. The guest owns these objects, so the bridge
// has to work on the guest's real MSVC STL layouts, not host shadows.
extern "C" u32 TRT_STDCALL trt_GetCurrentThreadId(void);
// Host chore queue: the Vista threadpool in bridge_thread.cpp (Wine binds a
// chore to a Win32 threadpool work item; Tiramisu's pool is the same pool).
extern "C" void* trt_msvcp140_schedule_chore(void* cb, void* arg);
extern "C" void trt_msvcp140_release_chore(void* work);

namespace {

// std::function<void()> on win64 (MSVC STL _Func_class): _Small_object_num_ptrs
// == 8, so 64 bytes total with the _Impl pointer in the last slot at offset 56.
// The impl's _Func_base vtable is [0] _Copy, [1] _Move, [2] _Do_call,
// [3] _Target_type, [4] _Delete_this(bool) - the order msvcp140!_CallInContext
// consumes, ABI-stable since VS2015.
constexpr u32 kStdFunctionImplOffset = 56;
constexpr u32 kFuncBaseDoCallSlot = 2;
constexpr u32 kFuncBaseDeleteThisSlot = 4;
// Wine details.c task_continuation_context: 9 bytes (pointer + kind byte),
// 16 with x64 padding; the private ctor zeroes the whole object.
constexpr u32 kTaskContinuationContextSize = 16;
// Wine details.c _Threadpool_chore: { PTP_WORK work; void (cdecl *cb)(void*); void *arg; }
constexpr u32 kChoreCallbackOffset = 8;
constexpr u32 kChoreArgOffset = 16;

// _ContextCallback's captured state is consumed only by _CallInContext, and
// concrt's private layout is not published, so the capture is recorded here per
// guest object instead of written into fields at guessed offsets (a wrong
// offset would corrupt the guest's stack objects). _Reset drops the entry.
std::mutex g_concrt_ctx_mu;
std::unordered_map<u64, u32> g_concrt_ctx_owner;
constexpr size_t kConcrtCtxMaxEntries = 4096;

void concrt_ctx_capture(u64 self_va) {
  if (!self_va) return;
  std::lock_guard<std::mutex> lk(g_concrt_ctx_mu);
  if (g_concrt_ctx_owner.size() >= kConcrtCtxMaxEntries) {
    // Captured-but-never-reset callbacks are abandoned; drop the table so a
    // long session cannot grow it without bound.
    g_concrt_ctx_owner.clear();
    trt_core_log("msvcp140: _ContextCallback capture table full, cleared");
  }
  g_concrt_ctx_owner[self_va] = trt_GetCurrentThreadId();
}

void concrt_ctx_reset(u64 self_va) {
  if (!self_va) return;
  std::lock_guard<std::mutex> lk(g_concrt_ctx_mu);
  g_concrt_ctx_owner.erase(self_va);
}

bool concrt_ctx_owner_tid(u64 self_va, u32* tid_out) {
  if (!self_va) return false;
  std::lock_guard<std::mutex> lk(g_concrt_ctx_mu);
  const auto it = g_concrt_ctx_owner.find(self_va);
  if (it == g_concrt_ctx_owner.end()) return false;
  if (tid_out) *tid_out = it->second;
  return true;
}

// Wine details.c:_ContextCallback__CallInContext: run the stored std::function
// and destroy the by-value temporary through its own _Delete_this(bool). There is
// no COM STA in the bridge to marshal a continuation onto, so a callable captured
// on another thread is invoked inline and reported once (never silently).
void concrt_call_std_function(u64 self_va, u64 func_va) {
  if (!func_va) return;
  const u64 impl_va = pe64_read_ptr(nullptr, func_va + kStdFunctionImplOffset);
  if (!impl_va) {
    static std::atomic<bool> warned{false};
    if (!warned.exchange(true))
      trt_core_log("msvcp140: _CallInContext with an empty std::function");
    return;
  }
  u32 owner_tid = 0;
  if (concrt_ctx_owner_tid(self_va, &owner_tid) &&
      owner_tid != trt_GetCurrentThreadId()) {
    static std::atomic<bool> warned{false};
    if (!warned.exchange(true)) {
      char line[224];
      snprintf(line, sizeof(line),
               "msvcp140: _CallInContext runs inline on thread %u, captured on "
               "thread %u (no COM STA marshalling in the bridge)",
               (unsigned)trt_GetCurrentThreadId(), (unsigned)owner_tid);
      trt_core_log(line);
    }
  }
  const u64 vtable_va = pe64_read_ptr(nullptr, impl_va);
  if (!vtable_va) {
    trt_core_log("msvcp140: _CallInContext callable without a vtable");
    return;
  }
  const u64 do_call_va = pe64_read_ptr(
      nullptr, vtable_va + (u64)kFuncBaseDoCallSlot * sizeof(void*));
  if (!do_call_va) {
    trt_core_log("msvcp140: _CallInContext callable has no _Do_call slot");
    return;
  }
  typedef void(TRT_GUEST_ABI * do_call_fn)(void*);
  reinterpret_cast<do_call_fn>(static_cast<uintptr_t>(do_call_va))(as_ptr(impl_va));
  // By-value parameter destruction, exactly as std::function::~function does it:
  // a heap-allocated impl is deallocated, an in-situ one is only destroyed.
  // In-situ means the _Impl pointer lies inside the 64-byte std::function
  // object itself (small-object buffer at func+0..56); impl != func alone
  // does NOT mean heap, a real small callable's _Impl is func+offset.
  const u64 delete_this_va = pe64_read_ptr(
      nullptr, vtable_va + (u64)kFuncBaseDeleteThisSlot * sizeof(void*));
  if (delete_this_va) {
    typedef void(TRT_GUEST_ABI * delete_this_fn)(void*, u32);
    const bool heap_impl = impl_va < func_va || impl_va >= func_va + 64;
    reinterpret_cast<delete_this_fn>(static_cast<uintptr_t>(delete_this_va))(
        as_ptr(impl_va), heap_impl ? 1u : 0u);
  }
}

// _TaskEventLogger's six _Log* methods only raise ETW task-scheduling events in
// MSVC (Concurrency::details tracing); they carry no task state and their effect
// is unobservable without a trace consumer, so this is a real null log sink that
// records nothing - not a stub pretending to have logged.
void concrt_task_event_log(u64 self_va) { (void)self_va; }

// Wine details.c leaves _ExceptionHolder::ReportUnhandledError a FIXME stub. The
// holder's exception_ptr field layout is not published, so the honest surface is
// the report itself: MSVC would rethrow and terminate the process, we log the
// holder instead of swallowing it (a guest that lands here has already failed).
void concrt_report_unhandled_error(u64 self_va) {
  char line[192];
  snprintf(line, sizeof(line),
           "concurrency: unhandled exception in a PPL task (exception holder %p): "
           "the task's exception was never observed", as_ptr(self_va));
  trt_core_log(line);
}

// details::_ReportUnobservedException takes no arguments at all (Wine's
// msvcp140.spec marks it @ stub), so the report is all we can surface.
void concrt_report_unobserved_exception(void) {
  static std::atomic<u32> seen{0};
  const u32 n = seen.fetch_add(1) + 1;
  if (n <= 8 || n % 256 == 0) {
    char line[192];
    snprintf(line, sizeof(line),
             "concurrency: _ReportUnobservedException #%u - a task was destroyed "
             "without its exception being observed", (unsigned)n);
    trt_core_log(line);
  }
}

// Wine details.c:_Schedule_chore: enqueue chore->callback(chore->arg) on a pool
// worker and hand the guest a work handle (opaque to it). 0 = scheduled, -1 = no
// threadpool work could be created, the same contract as Wine.
i32 concrt_schedule_chore(u64 chore_va) {
  if (!chore_va) return -1;
  const u64 cb_va = pe64_read_ptr(nullptr, chore_va + kChoreCallbackOffset);
  const u64 arg_va = pe64_read_ptr(nullptr, chore_va + kChoreArgOffset);
  if (!cb_va) {
    trt_core_log("msvcp140: _Schedule_chore with a null callback");
    return -1;
  }
  void* work = trt_msvcp140_schedule_chore(as_ptr(cb_va), as_ptr(arg_va));
  if (!work) return -1;
  pe64_write_ptr(nullptr, chore_va, as_va(work));
  return 0;
}

// Wine details.c:_Release_chore: close the work item and clear the guest field.
void concrt_release_chore(u64 chore_va) {
  if (!chore_va) return;
  const u64 work_va = pe64_read_ptr(nullptr, chore_va);
  if (!work_va) return;
  trt_msvcp140_release_chore(as_ptr(work_va));
  pe64_write_ptr(nullptr, chore_va, 0);
}

}  // namespace

// ---- PE64 msvcp140 TRT_GUEST_ABI adapters (exported via k_msvcp140_fns) ----
static void* TRT_GUEST_ABI msvcp_sb_ctor(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_streambuf_ctor(&env, as_va(self)));
}
static void* TRT_GUEST_ABI msvcp_sb_dtor(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  trt_msvcp140_streambuf_dtor(&env, as_va(self));
  return self;
}
static void* TRT_GUEST_ABI msvcp_sb_vector_dtor(void* self, u32 flags) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  trt_msvcp140_streambuf_dtor(&env, as_va(self));
  if (flags & 1u) crt_free(self);
  return self;
}
static void TRT_GUEST_ABI msvcp_sb_init_empty(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  trt_msvcp140_streambuf_init_empty(&env, as_va(self));
}
// basic_streambuf::_Init with the six area parameters (Geometry Dash run 63).
// The mangled order (char**, char**, int*, char**, char**, int*) is exactly
// (gf, gn, gc, pf, pn, pc) — forward in order, no reinterpretation.
static void TRT_GUEST_ABI msvcp_sb_init(void* self, char** gf, char** gn, int* gc,
                                        char** pf, char** pn, int* pc) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  trt_msvcp140_streambuf_init(&env, as_va(self), as_va(gf), as_va(gn), as_va(gc),
                              as_va(pf), as_va(pn), as_va(pc));
}
static void TRT_GUEST_ABI msvcp_sb_lock(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  trt_msvcp140_streambuf_lock(&env, as_va(self));
}
static void TRT_GUEST_ABI msvcp_sb_unlock(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  trt_msvcp140_streambuf_unlock(&env, as_va(self));
}
static i32 TRT_GUEST_ABI msvcp_sb_overflow(void*, i32) { return -1; }
static i32 TRT_GUEST_ABI msvcp_sb_pbackfail(void* self, i32 ch) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_streambuf_pbackfail(&env, as_va(self), ch);
}
static i64 TRT_GUEST_ABI msvcp_sb_showmanyc(void*) { return 0; }
static i32 TRT_GUEST_ABI msvcp_sb_underflow(void*) { return -1; }
static i32 TRT_GUEST_ABI msvcp_sb_uflow(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_streambuf_uflow(&env, as_va(self));
}
static i64 TRT_GUEST_ABI msvcp_sb_xsgetn(void* self, char* dst, i64 count) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_streambuf_xsgetn(&env, as_va(self), as_va(dst), count);
}
static i64 TRT_GUEST_ABI msvcp_sb_xsputn(void* self, const char* src, i64 count) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_streambuf_xsputn(&env, as_va(self), as_va(src), count);
}
static void* TRT_GUEST_ABI msvcp_sb_seekoff(void* self, void* ret, i64 off, i32 way, i32 mode) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_streambuf_seekoff(&env, as_va(self), as_va(ret), off, way, mode));
}
static void* TRT_GUEST_ABI msvcp_sb_seekpos(void* self, void* ret, const void* pos, i32 mode) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_streambuf_seekpos(&env, as_va(self), as_va(ret), as_va(pos), mode));
}
static void* TRT_GUEST_ABI msvcp_sb_setbuf(void* self, char* buf, i64 count) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_streambuf_setbuf(&env, as_va(self), as_va(buf), count));
}
static i32 TRT_GUEST_ABI msvcp_sb_sync(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_streambuf_sync(&env, as_va(self));
}
static void TRT_GUEST_ABI msvcp_sb_imbue(void* self, const void* loc) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  trt_msvcp140_streambuf_imbue(&env, as_va(self), as_va(loc));
}
static i32 TRT_GUEST_ABI msvcp_sb_sputc(void* self, char c) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_streambuf_sputc(&env, as_va(self), static_cast<unsigned char>(c));
}
static i64 TRT_GUEST_ABI msvcp_sb_sputn(void* self, const char* s, i64 n) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_streambuf_sputn(&env, as_va(self), as_va(s), n);
}
static void TRT_GUEST_ABI msvcp_sb_setg(void* self, char* first, char* next, char* last) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  trt_msvcp140_streambuf_setg(&env, as_va(self), as_va(first), as_va(next), as_va(last));
}
static void TRT_GUEST_ABI msvcp_sb_setp3(void* self, char* first, char* next, char* last) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  trt_msvcp140_streambuf_setp(&env, as_va(self), as_va(first), as_va(next), as_va(last));
}
static void TRT_GUEST_ABI msvcp_sb_setp2(void* self, char* first, char* last) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  trt_msvcp140_streambuf_setp(&env, as_va(self), as_va(first), as_va(first), as_va(last));
}

// Inline basic_streambuf<char> buffer-pointer accessors (Wine dlls/msvcp90/ios.c).
static i64 TRT_GUEST_ABI msvcp_sb_gnavail(void* self) {
  if (!self) return 0;
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return sb_gnavail(&env, get_abi_offsets(true), as_va(self));
}
static i64 TRT_GUEST_ABI msvcp_sb_pnavail(void* self) {
  if (!self) return 0;
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return sb_pnavail(&env, get_abi_offsets(true), as_va(self));
}
static char* TRT_GUEST_ABI msvcp_sb_eback(void* self) {
  if (!self) return nullptr;
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  const u64 p = pe64_read_ptr(nullptr, as_va(self) + off.sb_prbuf);
  return p ? reinterpret_cast<char*>(static_cast<uintptr_t>(pe64_read_ptr(nullptr, p))) : nullptr;
}
static char* TRT_GUEST_ABI msvcp_sb_gptr(void* self) {
  if (!self) return nullptr;
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  const u64 p = pe64_read_ptr(nullptr, as_va(self) + off.sb_prpos);
  return p ? reinterpret_cast<char*>(static_cast<uintptr_t>(pe64_read_ptr(nullptr, p))) : nullptr;
}
static char* TRT_GUEST_ABI msvcp_sb_egptr(void* self) {
  if (!self) return nullptr;
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  const u64 prpos = pe64_read_ptr(nullptr, as_va(self) + off.sb_prpos);
  const u64 prsize = pe64_read_ptr(nullptr, as_va(self) + off.sb_prsize);
  if (!prpos) return nullptr;
  const u64 cur = pe64_read_ptr(nullptr, prpos);
  const i32 cnt = prsize ? pe64_read_i32(nullptr, prsize) : 0;
  return reinterpret_cast<char*>(static_cast<uintptr_t>(cur + static_cast<i64>(cnt)));
}
static char* TRT_GUEST_ABI msvcp_sb_pbase(void* self) {
  if (!self) return nullptr;
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  const u64 p = pe64_read_ptr(nullptr, as_va(self) + off.sb_pwbuf);
  return p ? reinterpret_cast<char*>(static_cast<uintptr_t>(pe64_read_ptr(nullptr, p))) : nullptr;
}
static char* TRT_GUEST_ABI msvcp_sb_pptr(void* self) {
  if (!self) return nullptr;
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  const u64 p = pe64_read_ptr(nullptr, as_va(self) + off.sb_pwpos);
  return p ? reinterpret_cast<char*>(static_cast<uintptr_t>(pe64_read_ptr(nullptr, p))) : nullptr;
}
static char* TRT_GUEST_ABI msvcp_sb_epptr(void* self) {
  if (!self) return nullptr;
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  const u64 pwpos = pe64_read_ptr(nullptr, as_va(self) + off.sb_pwpos);
  const u64 pwsize = pe64_read_ptr(nullptr, as_va(self) + off.sb_pwsize);
  if (!pwpos) return nullptr;
  const u64 cur = pe64_read_ptr(nullptr, pwpos);
  const i32 cnt = pwsize ? pe64_read_i32(nullptr, pwsize) : 0;
  return reinterpret_cast<char*>(static_cast<uintptr_t>(cur + static_cast<i64>(cnt)));
}
static void TRT_GUEST_ABI msvcp_sb_gbump(void* self, i32 delta) {
  if (!self) return;
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  sb_gbump_inline(&env, get_abi_offsets(true), as_va(self), delta);
}
static void TRT_GUEST_ABI msvcp_sb_pbump(void* self, i32 delta) {
  if (!self) return;
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  sb_pbump_inline(&env, get_abi_offsets(true), as_va(self), delta);
}
static char* TRT_GUEST_ABI msvcp_sb_gninc(void* self) {
  if (!self) return nullptr;
  char* cur = msvcp_sb_gptr(self);
  msvcp_sb_gbump(self, 1);
  return cur;
}
static char* TRT_GUEST_ABI msvcp_sb_gndec(void* self) {
  if (!self) return nullptr;
  msvcp_sb_gbump(self, -1);
  return msvcp_sb_gptr(self);
}
static char* TRT_GUEST_ABI msvcp_sb_pninc(void* self) {
  if (!self) return nullptr;
  char* cur = msvcp_sb_pptr(self);
  msvcp_sb_pbump(self, 1);
  return cur;
}
static i32 TRT_GUEST_ABI msvcp_sb_sgetc(void* self) {
  if (!self) return -1;
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  if (sb_gnavail(&env, off, as_va(self)) > 0) {
    char* cur = msvcp_sb_gptr(self);
    return cur ? static_cast<i32>(static_cast<u8>(*cur)) : -1;
  }
  return env.vcall_sb_underflow ? env.vcall_sb_underflow(env.user, as_va(self)) : -1;
}
static i32 TRT_GUEST_ABI msvcp_sb_sbumpc(void* self) {
  if (!self) return -1;
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  if (sb_gnavail(&env, off, as_va(self)) > 0) {
    char* cur = msvcp_sb_gptr(self);
    if (!cur) return -1;
    const i32 ch = static_cast<i32>(static_cast<u8>(*cur));
    sb_gbump_inline(&env, off, as_va(self), 1);
    return ch;
  }
  return env.vcall_sb_uflow ? env.vcall_sb_uflow(env.user, as_va(self)) : -1;
}
static void* TRT_GUEST_ABI msvcp_sb_getloc(void* self, void* ret) {
  if (!ret) return nullptr;
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  const u64 loc_va = self ? pe64_read_ptr(nullptr, as_va(self) + off.sb_loc) : 0;
  if (loc_va) {
    memcpy(ret, as_ptr(loc_va), off.loc_size);
  } else {
    memset(ret, 0, off.loc_size);
  }
  return ret;
}

// basic_ios<char> adapters
static void* TRT_GUEST_ABI msvcp_basic_ios_ctor(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_ios_ctor(&env, as_va(self)));
}
static void* TRT_GUEST_ABI msvcp_basic_ios_dtor(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  trt_msvcp140_basic_ios_dtor(&env, as_va(self));
  return self;
}
static void* TRT_GUEST_ABI msvcp_basic_ios_vector_dtor(void* self, u32 flags) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  trt_msvcp140_basic_ios_dtor(&env, as_va(self));
  if (flags & 1u) crt_free(self);
  return self;
}
static void TRT_GUEST_ABI msvcp_basic_ios_clear(void* self, i32 state, u8 reraise) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  trt_msvcp140_basic_ios_clear(&env, as_va(self), state, reraise != 0);
}
static void TRT_GUEST_ABI msvcp_basic_ios_setstate(void* self, i32 state, u8 reraise) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  trt_msvcp140_basic_ios_setstate(&env, as_va(self), state, reraise != 0);
}
static void* TRT_GUEST_ABI msvcp_basic_ios_rdbuf(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_ios_rdbuf_get(&env, as_va(self)));
}
static void* TRT_GUEST_ABI msvcp_basic_ios_tie(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_ios_tie_get(&env, as_va(self)));
}
static char TRT_GUEST_ABI msvcp_basic_ios_fill(void* self) {
  if (!self) return ' ';
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  return static_cast<char>(pe64_read_u8(nullptr, as_va(self) + off.bios_fillch));
}

// basic_istream / basic_ostream / basic_iostream adapters
// Run 34 follow-up: exported ctors are most-derived forms, so virt_init is
// hardcoded true. The mangled signatures carry no such parameter -- a
// wrapper declaring one would read a garbage register from a real guest
// call, and virt_init==false on a fresh object leaves basic_ios
// unconstructed. Internal base construction uses the core ctors directly.
static void* TRT_GUEST_ABI msvcp_basic_istream_ctor(void* self, void* strbuf, u8 isstd) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_istream_ctor(&env, as_va(self), as_va(strbuf), isstd != 0,
                                                false, true));
}
static void* TRT_GUEST_ABI msvcp_basic_istream_ctor_init(void* self, void* strbuf, u8 isstd,
                                                         u8 noinit) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_istream_ctor(&env, as_va(self), as_va(strbuf), isstd != 0,
                                                noinit != 0, true));
}
static void* TRT_GUEST_ABI msvcp_basic_istream_ctor_simple(void* self, void* strbuf) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_istream_ctor(&env, as_va(self), as_va(strbuf), false, false,
                                                true));
}
static void* TRT_GUEST_ABI msvcp_basic_istream_read(void* self, char* dst, i64 count) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_istream_read(&env, as_va(self), as_va(dst), count));
}
static void* TRT_GUEST_ABI msvcp_basic_istream_seekg(void* self, i64 off, i32 dir) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_istream_seekg(&env, as_va(self), off, dir));
}
static void* TRT_GUEST_ABI msvcp_basic_istream_tellg(void* self, void* ret) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_istream_tellg(&env, as_va(self), as_va(ret)));
}
static void* TRT_GUEST_ABI msvcp_basic_ostream_ctor(void* self, void* strbuf, u8 isstd) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_ostream_ctor(&env, as_va(self), as_va(strbuf), isstd != 0,
                                                true));
}
static void* TRT_GUEST_ABI msvcp_basic_ostream_ctor_simple(void* self, void* strbuf) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_ostream_ctor(&env, as_va(self), as_va(strbuf), false,
                                                true));
}
static void* TRT_GUEST_ABI msvcp_basic_ostream_flush(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_ostream_flush(&env, as_va(self)));
}
static void TRT_GUEST_ABI msvcp_basic_ostream_osfx(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  trt_msvcp140_basic_ostream_osfx(&env, as_va(self));
}
static void* TRT_GUEST_ABI msvcp_basic_ostream_write(void* self, const char* src, i64 count) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_ostream_write(&env, as_va(self), as_va(src), count));
}
static void* TRT_GUEST_ABI msvcp_basic_ostream_print_double(void* self, double val) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_ostream_print_double(&env, as_va(self), val));
}
static void* TRT_GUEST_ABI msvcp_basic_ostream_print_float(void* self, float val) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_ostream_print_double(&env, as_va(self), static_cast<double>(val)));
}
static void* TRT_GUEST_ABI msvcp_basic_ostream_print_func_ios_base(void* self, void* pfunc) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_ostream_print_func_ios_base(&env, as_va(self), as_va(pfunc)));
}

// ---- run20: msvcp140 iostream remainder + exception_ptr + _Cnd_* exit queue ---
// (Wine dlls/msvcp90/{ios,locale,misc}.c, dlls/msvcrt/exception_ptr.c @ 42c95e676ec8)
static void* TRT_GUEST_ABI msvcp_basic_ios_rdbuf_set(void* self, void* sb) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_ios_rdbuf_set(&env, as_va(self), as_va(sb)));
}
static u8 TRT_GUEST_ABI msvcp_ios_base_bad(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_ios_base_bad(&env, as_va(self)) ? 1u : 0u;
}
static i32 TRT_GUEST_ABI msvcp_ios_base_rdstate(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_ios_base_rdstate(&env, as_va(self));
}
static void* TRT_GUEST_ABI msvcp_basic_streambuf_pubsetbuf(void* self, char* buf, i64 count) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_streambuf_pubsetbuf(&env, as_va(self), as_va(buf), count));
}
static void* TRT_GUEST_ABI msvcp_basic_ostream_print_ptr(void* self, const void* val) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_ostream_print_ptr(&env, as_va(self), as_va(val)));
}
static i64 TRT_GUEST_ABI msvcp_basic_istream_gcount(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_basic_istream_gcount(&env, as_va(self));
}
static void* TRT_GUEST_ABI msvcp_basic_istream_seekg_fpos(void* self, const void* pos) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_istream_seekg_fpos(&env, as_va(self), as_va(pos)));
}
static void* TRT_GUEST_ABI msvcp_basic_ostream_print_int(void* self, i32 val) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp120_basic_ostream_print_long(&env, as_va(self), val));
}
static void* TRT_GUEST_ABI msvcp_basic_ostream_print_int64(void* self, i64 val) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp120_basic_ostream_print_int64(&env, as_va(self), val));
}
static void* TRT_GUEST_ABI msvcp_basic_ostream_print_streambuf(void* self, void* sb) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp120_basic_ostream_print_streambuf(&env, as_va(self), as_va(sb)));
}
static void* TRT_GUEST_ABI msvcp120_basic_istream_read_uint(void* self, u32* val) {
  const trt_msvcp140_env env = make_pe64_msvcp_env(120);
  return as_ptr(trt_msvcp120_basic_istream_read_uint(&env, as_va(self), as_va(val)));
}
// Wine dlls/msvcp90/misc.c:938-984 (register/unregister @ 42c95e676ec8)
static void TRT_GUEST_ABI msvcp_cnd_register_at_thread_exit(void* cnd, void* mtx, i32* owned) {
  trt_msvcp140_cnd_register_at_thread_exit(as_va(cnd), as_va(mtx), as_va(owned));
}
static void TRT_GUEST_ABI msvcp_cnd_unregister_at_thread_exit(void* mtx) {
  trt_msvcp140_cnd_unregister_at_thread_exit(as_va(mtx));
}
// _Raise_handler: the MSVC runtime's exception-raise hook, a function
// pointer variable (initially null). The guest reads/writes it to install
// a custom handler that runs when an exception is raised.
static void (*g_pe64_msvcp_raise_handler)(const void*) = nullptr;

// Forward: __ExceptionPtrAssign is defined below (Wine exception_ptr.c:113).
static void TRT_GUEST_ABI msvcp_exception_ptr_assign(void* ep, const void* src);

// __ExceptionPtrCopy: same as __ExceptionPtrAssign (copy the record/ref
// pointers, bump the refcount). Destroy the destination first.
static void TRT_GUEST_ABI msvcp_exception_ptr_copy(void* dest, const void* src) {
  if (!dest) return;
  msvcp_exception_ptr_assign(dest, src);
}

// __ExceptionPtrDestroy: drop the reference (pe64_exception_ptr_destroy
// frees the record/data/ref when the count reaches zero).
static void TRT_GUEST_ABI msvcp_exception_ptr_destroy_fn(void* ep) {
  pe64_exception_ptr_destroy(as_va(ep));
}

// __ExceptionPtrToBool: true when the exception_ptr holds an exception.
static u8 TRT_GUEST_ABI msvcp_exception_ptr_to_bool(const void* ep) {
  if (!ep) return 0;
  return pe64_read_ptr(nullptr, as_va(ep)) != 0 ? 1 : 0;
}

// __ExceptionPtrRethrow: rethrow the stored exception through
// _CxxThrowException with its saved object and throw info.
static void TRT_GUEST_ABI msvcp_exception_ptr_rethrow(const void* ep) {
  if (!ep) return;
  const u64 ep_va = as_va(ep);
  const u64 rec_va = pe64_read_ptr(nullptr, ep_va);
  if (!rec_va) return;
  pe64_exception_record rec{};
  memcpy(&rec, as_ptr(rec_va), sizeof(rec));
  if (rec.code != kCxxExceptionCode) return;
  typedef void(TRT_GUEST_ABI * pfn_cxx_throw)(void*, const void*);
  void* resolved = trt_resolve_module(nullptr, "vcruntime140.dll", "_CxxThrowException", 0);
  pfn_cxx_throw throw_fn = resolved ? reinterpret_cast<pfn_cxx_throw>(resolved)
                                    : &crt__CxxThrowException;
  throw_fn(as_ptr(rec.info[1]), as_ptr(rec.info[2]));
}

// __ExceptionPtrCreate: capture the exception currently being handled
// into *ep. The bridge does not yet track a "current exception"
// (crt___current_exception also returns null), so there is nothing to
// capture: this leaves *ep empty, which is the correct result when no
// C++ exception is being handled. A non-empty capture needs thread-local
// current-exception tracking in the EH personality; that is a separate
// piece of work, not a missing import.
static void TRT_GUEST_ABI msvcp_exception_ptr_create(void* ep) {
  if (!ep) return;
  pe64_write_ptr(nullptr, as_va(ep), 0);
  pe64_write_ptr(nullptr, as_va(ep) + sizeof(void*), 0);
  trt_core_log("msvcp140: __ExceptionPtrCreate with no tracked current exception (empty)");
}

// Wine dlls/msvcrt/exception_ptr.c:113-123 (__ExceptionPtrAssign @ 42c95e676ec8)
static void TRT_GUEST_ABI msvcp_exception_ptr_assign(void* ep, const void* src) {
  const u64 ep_va = as_va(ep), src_va = as_va(src);
  if (ep_va == src_va) return;  // self-assign is a no-op (destroy would free src first)
  pe64_exception_ptr_destroy(ep_va);
  const u64 rec_va = pe64_read_ptr(nullptr, src_va);
  const u64 ref_va = pe64_read_ptr(nullptr, src_va + sizeof(void*));
  pe64_write_ptr(nullptr, ep_va, rec_va);
  pe64_write_ptr(nullptr, ep_va + sizeof(void*), ref_va);
  if (ref_va) {
    trt_InterlockedIncrement(reinterpret_cast<volatile i32*>(
        static_cast<uintptr_t>(ref_va)));
  }
}
// Wine dlls/msvcrt/exception_ptr.c:236-255 (__ExceptionPtrCopyException @ 42c95e676ec8)
static void TRT_GUEST_ABI msvcp_exception_ptr_copy_exception(void* ep, void* object,
                                                             const void* type) {
  const u64 ep_va = as_va(ep);
  pe64_exception_ptr_destroy(ep_va);
  pe64_write_ptr(nullptr, ep_va, 0);
  pe64_write_ptr(nullptr, ep_va + sizeof(void*), 0);
  if (!ep_va || !object || !type) {
    trt_core_log("msvcp140: __ExceptionPtrCopyException without exception object/type");
    return;
  }
  u64 base = 0;
  trt_RtlPcToFileHeader(as_va(type), &base);
  if (!base) {
    trt_core_log("msvcp140: __ExceptionPtrCopyException type outside a guest image");
    return;
  }
  pe64_cxx_exception_type et{};
  memcpy(&et, as_ptr(as_va(type)), sizeof(et));
  if (!et.type_info_table) {
    trt_core_log("msvcp140: __ExceptionPtrCopyException without a type table");
    return;
  }
  pe64_cxx_type_info_table table{};
  memcpy(&table, as_ptr(base + (u64)et.type_info_table), sizeof(table));
  if (!table.count || !table.info[0]) {
    trt_core_log("msvcp140: __ExceptionPtrCopyException empty type table");
    return;
  }
  pe64_cxx_type_info ti{};
  memcpy(&ti, as_ptr(base + (u64)table.info[0]), sizeof(ti));
  if (!ti.size) {
    trt_core_log("msvcp140: __ExceptionPtrCopyException zero-size exception type");
    return;
  }
  void* data = crt_malloc(ti.size);
  void* rec = crt_malloc(sizeof(pe64_exception_record));
  void* ref = crt_malloc(sizeof(i32));
  if (!data || !rec || !ref) {
    crt_free(data);
    crt_free(rec);
    crt_free(ref);
    trt_core_log("msvcp140: __ExceptionPtrCopyException out of memory");
    return;
  }
  memset(data, 0, ti.size);
  pe64_copy_exception(as_va(object), as_va(data), ti, base);
  pe64_exception_record r{};
  r.code = kCxxExceptionCode;
  r.flags = 1u;  // EXCEPTION_NONCONTINUABLE
  r.num_params = kCxxExceptionParams;
  r.info[0] = kCxxFrameMagicVc6;
  r.info[1] = as_va(data);
  r.info[2] = as_va(type);
  r.info[3] = base;
  memcpy(rec, &r, sizeof(r));
  *reinterpret_cast<volatile i32*>(ref) = 1;
  pe64_write_ptr(nullptr, ep_va, as_va(rec));
  pe64_write_ptr(nullptr, ep_va + sizeof(void*), as_va(ref));
}
static void* TRT_GUEST_ABI msvcp_basic_iostream_ctor(void* self, void* strbuf) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_iostream_ctor(&env, as_va(self), as_va(strbuf), true));
}
// Wine ios.c:6373,8273,11335: non-vbase stream dtors do not destroy virtual base basic_ios.
static void* TRT_GUEST_ABI msvcp_stream_dtor(void* self) { return self; }
// Wine ios.c:6373,8273,11335: the vector-deleting dtor (??_E) of a stream with a
// virtual base receives the DERIVED object, not the basic_ios subobject. Adjust
// through the vbtable first: basic_ios_dtor's offsets are basic_ios-relative,
// so destroying at the derived base would free fmtflags/precision/width as if
// they were heap pointers (heap corruption on stream destruction).
static void* TRT_GUEST_ABI msvcp_stream_vbase_vector_dtor(void* self, u32 flags) {
  if (!self) return nullptr;
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  const u64 ios_va = get_basic_ios_va(&env, as_va(self));
  if (ios_va) trt_msvcp140_basic_ios_dtor(&env, ios_va);
  if (flags & 1u) crt_free(self);
  return self;
}

// setprecision / codecvt / _Xlength_error / _MP_* adapters
static void TRT_GUEST_ABI msvcp_setprecision_func(void* ios_base, i64 prec) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  trt_msvcp140_setprecision_apply(&env, as_va(ios_base), prec);
}
static void* TRT_GUEST_ABI msvcp_setprecision(void* ret, i64 prec) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_setprecision(&env, as_va(ret),
                                          as_va(reinterpret_cast<const void*>(&msvcp_setprecision_func)),
                                          prec));
}
static i32 TRT_GUEST_ABI msvcp_codecvt_in(void*, void*, const char* from, const char* from_end,
                                          const char** from_next, char* to, char* to_end,
                                          char** to_next) {
  u64 fn_va = 0, tn_va = 0;
  const i32 res = trt_msvcp140_codecvt_char_in(as_va(from), as_va(from_end), &fn_va,
                                               as_va(to), as_va(to_end), &tn_va);
  if (from_next) *from_next = static_cast<const char*>(as_ptr(fn_va));
  if (to_next) *to_next = static_cast<char*>(as_ptr(tn_va));
  return res;
}
static i32 TRT_GUEST_ABI msvcp_codecvt_out(void*, void*, const char* from, const char* from_end,
                                           const char** from_next, char* to, char* to_end,
                                           char** to_next) {
  u64 fn_va = 0, tn_va = 0;
  const i32 res = trt_msvcp140_codecvt_char_out(as_va(from), as_va(from_end), &fn_va,
                                                as_va(to), as_va(to_end), &tn_va);
  if (from_next) *from_next = static_cast<const char*>(as_ptr(fn_va));
  if (to_next) *to_next = static_cast<char*>(as_ptr(tn_va));
  return res;
}
static void TRT_GUEST_ABI msvcp_xlength_error(const char* msg) {
  trt_msvcp140_xlength_error_log(msg);
  pe64_throw_cxx(msg, false);
}
static void TRT_GUEST_ABI msvcp_mp_mul(u64* arr, u64 m0, u64 m1) {
  trt_msvcp140_mp_mul(arr, m0, m1);
}
static void TRT_GUEST_ABI msvcp_mp_add(u64* arr, u64 val) {
  trt_msvcp140_mp_add(arr, val);
}
static void TRT_GUEST_ABI msvcp_mp_rem(u64* arr, u64 d) {
  trt_msvcp140_mp_rem(arr, d);
}
static u64 TRT_GUEST_ABI msvcp_mp_get(const u64* arr) {
  return trt_msvcp140_mp_get(arr);
}

// ---- run34: Geometry Dash MSVCP140 gap batch ----
// _Lockit: the object is {int kind;} at offset 0. The four global kinds
// (0 locale, 1 malloc, 2 stream, 3 debug -- Wine dlls/msvcp90/msvcp90.h)
// each get a fixed guest-VA key (same precedent as kLocaleLockKey) so the
// host recursive mutex (pe64_mtx_lock) is shared by every _Lockit of that
// kind across the process. Out-of-range kinds clamp to 0; recursion is
// allowed by the recursive mutex, so nested _Lockits of one kind cannot
// deadlock.
static void* TRT_GUEST_ABI msvcp_lockit_ctor(void* self, i32 kind) {
  if (!self) return self;
  if (kind < 0 || kind > 3) kind = 0;
  pe64_write_i32(nullptr, as_va(self), kind);
  pe64_mtx_lock(nullptr, (u64)(0x7FFE1210 + kind));
  return self;
}
static void* TRT_GUEST_ABI msvcp_lockit_dtor(void* self) {
  if (!self) return self;
  const i32 kind = pe64_read_i32(nullptr, as_va(self));
  pe64_mtx_unlock(nullptr, (u64)(0x7FFE1210 + (kind >= 0 && kind <= 3 ? kind : 0)));
  return self;
}

// ios_base state accessors (Wine dlls/msvcp90/ios.c @ 42c95e676ec8). iostate
// bits: good 0, eof 1, fail 2, bad 4, hardfail 0x10, mask 0x17. fmtflags:
// skipws 1, unitbuf 2, uppercase 4, showbase 8, showpoint 0x10, showpos
// 0x20, left 0x40, right 0x80, internal 0x100, dec 0x200, oct 0x400,
// hex 0x800, scientific 0x1000, fixed 0x2000, boolalpha 0x4000. Mirrors
// msvcp_ios_base_bad. Null self: eof/fail true, good false, flags/width/setf 0.
static u8 TRT_GUEST_ABI msvcp_ios_base_eof(void* self) {
  if (!self) return 1;
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  return (pe64_read_i32(nullptr, as_va(self) + off.ib_state) & kIoEofbit) ? 1u : 0u;
}
static u8 TRT_GUEST_ABI msvcp_ios_base_fail(void* self) {
  if (!self) return 1;
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  return (pe64_read_i32(nullptr, as_va(self) + off.ib_state) & (kIoFailbit | kIoBadbit)) ? 1u : 0u;
}
// ios_base::operator bool (Geometry Dash run 63): true iff !fail(). Null
// self converts to false (0), unlike fail() which is true for null.
static u8 TRT_GUEST_ABI msvcp_ios_base_op_bool(void* self) {
  if (!self) return 0;
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  return (pe64_read_i32(nullptr, as_va(self) + off.ib_state) & (kIoFailbit | kIoBadbit)) ? 0u : 1u;
}
static u8 TRT_GUEST_ABI msvcp_ios_base_good(void* self) {
  if (!self) return 0;
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  return pe64_read_i32(nullptr, as_va(self) + off.ib_state) == 0 ? 1u : 0u;
}
static i32 TRT_GUEST_ABI msvcp_ios_base_flags(void* self) {
  if (!self) return 0;
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  return pe64_read_i32(nullptr, as_va(self) + off.ib_fmtfl);
}
static i64 TRT_GUEST_ABI msvcp_ios_base_width_get(void* self) {
  if (!self) return 0;
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  return pe64_read_i64(nullptr, as_va(self) + off.ib_wide);
}
static i64 TRT_GUEST_ABI msvcp_ios_base_width_set(void* self, i64 w) {
  if (!self) return 0;
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  const i64 old = pe64_read_i64(nullptr, as_va(self) + off.ib_wide);
  pe64_write_i64(nullptr, as_va(self) + off.ib_wide, w);
  return old;
}
static i32 TRT_GUEST_ABI msvcp_ios_base_setf(void* self, i32 fmtfl, i32 mask) {
  if (!self) return 0;
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  const i32 old = pe64_read_i32(nullptr, as_va(self) + off.ib_fmtfl);
  pe64_write_i32(nullptr, as_va(self) + off.ib_fmtfl, (old & ~mask) | (fmtfl & mask));
  return old;
}

// basic_istream<char>::operator>>(float&): reuses the msvcp120 float reader
// with a ver-140 env (Wine dlls/msvcp90/ios.c basic_istream_char_read_float).
static void* TRT_GUEST_ABI msvcp_basic_istream_read_float(void* self, float* val) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp120_basic_istream_read_float(&env, as_va(self), as_va(val)));
}

// basic_istream<char>::operator>>(ios_base& (*)(ios_base&)): calls the
// manipulator on this stream's basic_ios through env.call_ios_pfunc
// (pe64_call_ios_pfunc), mirroring msvcp_basic_ostream_print_func_ios_base.
static void* TRT_GUEST_ABI msvcp_basic_istream_read_manip(void* self, void* pfunc) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  const u64 bios_va = get_basic_ios_va(&env, as_va(self));
  if (bios_va && pfunc && env.call_ios_pfunc) {
    env.call_ios_pfunc(env.user, as_va(pfunc), bios_va);
  }
  return self;
}

// basic_istream<wchar_t> / basic_ostream<wchar_t>: char and wchar stream
// layouts are identical, only the element size differs (2 bytes). The
// wchar read/write go through the wchar core functions; seekg / seekg(fpos)
// / tellg / gcount are element-agnostic (they only forward to the
// streambuf's seekoff/seekpos) and reuse the char core functions directly.
// basic_ios::clear is char-agnostic and reuses msvcp_basic_ios_clear.
static void* TRT_GUEST_ABI msvcp_basic_istream_read_w(void* self, u16* dst, i64 count) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_istream_read_w(&env, as_va(self), as_va(dst), count));
}
static void* TRT_GUEST_ABI msvcp_basic_istream_seekg_w(void* self, i64 off, i32 dir) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_istream_seekg(&env, as_va(self), off, dir));
}
static void* TRT_GUEST_ABI msvcp_basic_istream_seekg_fpos_w(void* self, const void* pos) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_istream_seekg_fpos(&env, as_va(self), as_va(pos)));
}
static void* TRT_GUEST_ABI msvcp_basic_istream_tellg_w(void* self, void* ret) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_istream_tellg(&env, as_va(self), as_va(ret)));
}
static i64 TRT_GUEST_ABI msvcp_basic_istream_gcount_w(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_basic_istream_gcount(&env, as_va(self));
}
static void* TRT_GUEST_ABI msvcp_basic_ostream_write_w(void* self, const u16* src, i64 count) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_ostream_write_w(&env, as_va(self), as_va(src), count));
}

// basic_iostream<char> bool-init ctors: _Isstd is ignored (basic_ios_init
// ignores it, same as the istream/ostream forms). The (bool, bool) form
// passes _Noinit through so basic_ios is left uninitialized.
static void* TRT_GUEST_ABI msvcp_basic_iostream_ctor_bool(void* self, void* strbuf, u8 isstd) {
  (void)isstd;
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_iostream_ctor(&env, as_va(self), as_va(strbuf), true));
}
static void* TRT_GUEST_ABI msvcp_basic_iostream_ctor_bool2(void* self, void* strbuf, u8 isstd,
                                                           u8 noinit) {
  (void)isstd;
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_iostream_ctor_init(&env, as_va(self), as_va(strbuf),
                                                      noinit != 0, true));
}

// codecvt<char>: _Getcat (core), always_noconv (virtual dispatch through
// vtable slot 3: char facets answer 1, wchar facets 0), unshift (identity:
// ok, *to_next = to, mirroring msvcp120_codecvt_wchar_do_unshift).
static u64 TRT_GUEST_ABI msvcp_codecvt_char_getcat(void** pfacet, const void* loc) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_codecvt_char_getcat(&env, as_va(pfacet), as_va(loc));
}
static u8 TRT_GUEST_ABI msvcp_codecvt_base_always_noconv(const void* self) {
  // codecvt_base::always_noconv() is a non-virtual member that dispatches to
  // the virtual do_always_noconv at vtable slot 3. Unknown/null vtable:
  // false, never a guessed true.
  if (!self) return 0;
  const u64 vptr = pe64_read_ptr(nullptr, as_va(self));
  if (!vptr) return 0;
  const u64 fn = pe64_read_ptr(nullptr, vptr + 3u * sizeof(void*));
  if (!fn) return 0;
  return reinterpret_cast<u8(TRT_GUEST_ABI*)(const void*)>(static_cast<uintptr_t>(fn))(self)
             ? 1u
             : 0u;
}
static i32 TRT_GUEST_ABI msvcp_codecvt_char_unshift(const void* self, void* state, char* to,
                                                    char* to_end, char** to_next) {
  (void)self;
  (void)state;
  (void)to_end;
  if (to_next) *to_next = to;
  return 0;
}
// codecvt<char> vtable virtuals (slots 3-9 of g_pe64_vtable_codecvt_char):
// char is the identity conversion, so always_noconv/max_length/encoding are
// 1 and in/out are the existing noconv adapters.
static u8 TRT_GUEST_ABI msvcp_codecvt_char_do_always_noconv(const void*) { return 1; }
static i32 TRT_GUEST_ABI msvcp_codecvt_char_do_max_length(const void*) { return 1; }
static i32 TRT_GUEST_ABI msvcp_codecvt_char_do_encoding(const void*) { return 1; }
static i32 TRT_GUEST_ABI msvcp_codecvt_char_do_unshift(const void* self, void* state, char* to,
                                                       char* to_end, char** to_next) {
  return msvcp_codecvt_char_unshift(self, state, to, to_end, to_next);
}
static i64 TRT_GUEST_ABI msvcp_codecvt_char_do_length(const void*, void*, const char* from,
                                                      const char* from_end, u64 max) {
  const i64 avail = (i64)(from_end - from);
  return avail < 0 ? 0 : (avail < (i64)max ? avail : (i64)max);
}

// locale::_Getgloballocale: lazily creates the process-global locale once
// (under a static mutex) and returns the same _Locimp* on every call. The
// _Locimp is a fresh copy of the "C" locale (refs 1) in a 16-byte locale
// object (zeroed, _Locimp* at loc_ptr_off = 8).
// Forward: the global-locale creator is defined just below.
static void* TRT_GUEST_ABI msvcp_locale_getgloballocale();

// locale::classic: the "C" locale, returned by reference. The locale
// object is a persistent 16-byte guest allocation holding the global
// _Locimp* at loc_ptr_off (same layout msvcp_locale_getgloballocale
// builds). Created once; the global _Locimp never changes.
static void* TRT_GUEST_ABI msvcp_locale_classic() {
  static u64 g_classic_loc_va = 0;
  static std::mutex g_classic_lock;
  std::lock_guard<std::mutex> lk(g_classic_lock);
  if (g_classic_loc_va) return as_ptr(g_classic_loc_va);
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  const u64 loc_va = env.alloc(env.user, off.loc_size);
  if (!loc_va) return nullptr;
  memset(as_ptr(loc_va), 0, (size_t)off.loc_size);
  void* locimp = msvcp_locale_getgloballocale();
  if (locimp) env.write_ptr(env.user, loc_va + off.loc_ptr_off, as_va(locimp));
  g_classic_loc_va = loc_va;
  return as_ptr(loc_va);
}

static void* TRT_GUEST_ABI msvcp_locale_getgloballocale() {
  static std::mutex g_getglobal_lock;
  static u64 g_global_locimp_va = 0;
  std::lock_guard<std::mutex> lk(g_getglobal_lock);
  if (g_global_locimp_va) return as_ptr(g_global_locimp_va);
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  const u64 locimp_va = trt_msvcp120_locimp_new_copy(&env, 0);
  if (!locimp_va) return nullptr;
  const u64 loc_va = env.alloc(env.user, off.loc_size);
  if (!loc_va) {
    env.free_mem(env.user, locimp_va);
    return nullptr;
  }
  memset(as_ptr(loc_va), 0, (size_t)off.loc_size);
  env.write_ptr(env.user, loc_va + off.loc_ptr_off, locimp_va);
  g_global_locimp_va = locimp_va;
  return as_ptr(locimp_va);
}

// _Throw_Cpp_error / _Xout_of_range: mirror msvcp_xlength_error -- log, then
// throw through _CxxThrowException (Wine dlls/msvcp90/exception.c).
static void TRT_GUEST_ABI msvcp_throw_cpp_error(i32 code) {
  char buf[64];
  snprintf(buf, sizeof(buf), "msvcp140: _Throw_Cpp_error(%d)", code);
  trt_core_log(buf);
  pe64_throw_cxx("std::_Throw_Cpp_error", false);
}
static void TRT_GUEST_ABI msvcp_xout_of_range(const char* msg) {
  char buf[256];
  snprintf(buf, sizeof(buf), "msvcp140: _Xout_of_range(%s)", msg ? msg : "");
  trt_core_log(buf);
  pe64_throw_cxx(msg ? msg : "std::_Xout_of_range", false);
}

// _Xinvalid_argument: same shape as _Xout_of_range above -- log, then
// throw std::invalid_argument through _CxxThrowException.
static void TRT_GUEST_ABI msvcp_xinvalid_argument(const char* msg) {
  char buf[256];
  snprintf(buf, sizeof(buf), "msvcp140: _Xinvalid_argument(%s)", msg ? msg : "");
  trt_core_log(buf);
  pe64_throw_cxx(msg ? msg : "std::_Xinvalid_argument", false);
}

// _Mtx_lock / _Mtx_unlock: the _Mtx_t object is its own key into the host
// recursive-mutex table (pe64_mtx_lock/unlock); the contents are never
// read. Return 0 on success, 4 (_Thrd_error) on a null mutex.
static i32 TRT_GUEST_ABI msvcp_mtx_lock(void* mtx) {
  if (!mtx) return 4;
  pe64_mtx_lock(nullptr, as_va(mtx));
  return 0;
}
static i32 TRT_GUEST_ABI msvcp_mtx_unlock(void* mtx) {
  if (!mtx) return 4;
  pe64_mtx_unlock(nullptr, as_va(mtx));
  return 0;
}

// _Thrd_id: the calling thread's guest thread id (same value
// trt_GetCurrentThreadId returns). _Thrd_join: waits forever on the guest
// thread HANDLE and maps the result to MSVC _Thrd_result (0 success,
// 2 timed out, 4 error); a null handle is an error, never a fake success.
static u32 TRT_GUEST_ABI msvcp_thrd_id() { return trt_GetCurrentThreadId(); }

// _Thrd_sleep: sleep until the absolute time *xt (_Timespec64 {i64 sec;
// i32 nsec}). Returns 0 if it slept until the time, -1 if xt is null or
// the time has already passed (no sleep). Uses the host system clock.
static i32 TRT_GUEST_ABI msvcp_thrd_sleep(const void* xt) {
  if (!xt) return -1;
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  const u64 xt_va = as_va(xt);
  const i64 sec = env.read_i64(env.user, xt_va);
  const i32 nsec = env.read_i32(env.user, xt_va + 8);
  using namespace std::chrono;
  const auto target = system_clock::from_time_t((time_t)sec) + nanoseconds(nsec);
  if (target <= system_clock::now()) return -1;
  std::this_thread::sleep_until(target);
  return 0;
}
static i32 TRT_GUEST_ABI msvcp_thrd_join(void* thr) {
  if (!thr) return 4;
  const u32 rc = trt_WaitForSingleObject(as_va(thr), 0xFFFFFFFFu);
  if (rc == 0) return 0;
  if (rc == 0x102u) return 2;
  return 4;
}

// _Cnd_do_broadcast_at_thread_exit: drains this thread's registered
// cnd/mtx/owned-flag entries (the same queue _Cnd_register_at_thread_exit
// fills and trt_msvcp140_cnd_thread_exit drains).
extern "C" void trt_msvcp140_cnd_thread_exit(void);
static void TRT_GUEST_ABI msvcp_cnd_do_broadcast_at_thread_exit() {
  trt_msvcp140_cnd_thread_exit();
}

namespace {

// Synthesized PE64 vtables (COM-vtable pattern from bridge_d3d.cpp / Wine ios.c @ _MSVCP_VER=140).
const void* const g_pe64_vtable_sb[15] = {
    reinterpret_cast<const void*>(&msvcp_sb_vector_dtor),  // slot 0: vector_dtor
    reinterpret_cast<const void*>(&msvcp_sb_lock),         // slot 1: _Lock
    reinterpret_cast<const void*>(&msvcp_sb_unlock),       // slot 2: _Unlock
    reinterpret_cast<const void*>(&msvcp_sb_overflow),     // slot 3: overflow
    reinterpret_cast<const void*>(&msvcp_sb_pbackfail),    // slot 4: pbackfail
    reinterpret_cast<const void*>(&msvcp_sb_showmanyc),    // slot 5: showmanyc
    reinterpret_cast<const void*>(&msvcp_sb_underflow),    // slot 6: underflow
    reinterpret_cast<const void*>(&msvcp_sb_uflow),        // slot 7: uflow
    reinterpret_cast<const void*>(&msvcp_sb_xsgetn),       // slot 8: xsgetn
    reinterpret_cast<const void*>(&msvcp_sb_xsputn),       // slot 9: xsputn
    reinterpret_cast<const void*>(&msvcp_sb_seekoff),      // slot 10: seekoff
    reinterpret_cast<const void*>(&msvcp_sb_seekpos),      // slot 11: seekpos
    reinterpret_cast<const void*>(&msvcp_sb_setbuf),       // slot 12: setbuf
    reinterpret_cast<const void*>(&msvcp_sb_sync),         // slot 13: sync
    reinterpret_cast<const void*>(&msvcp_sb_imbue),        // slot 14: imbue
};
static_assert(sizeof(g_pe64_vtable_sb) / sizeof(g_pe64_vtable_sb[0]) == 15,
              "basic_streambuf<char> vtable must stay 15 slots (_MSVCP_VER=140)");

const void* const g_pe64_vtable_ios[1] = {
    reinterpret_cast<const void*>(&msvcp_basic_ios_vector_dtor),
};
const void* const g_pe64_vtable_istream[1] = {
    reinterpret_cast<const void*>(&msvcp_stream_vbase_vector_dtor),
};
const void* const g_pe64_vtable_ostream[1] = {
    reinterpret_cast<const void*>(&msvcp_stream_vbase_vector_dtor),
};
const void* const g_pe64_vtable_iostream[1] = {
    reinterpret_cast<const void*>(&msvcp_stream_vbase_vector_dtor),
};

// ---- PE64 msvcp120 adapters & DATA exports (shared core @ 42c95e676ec8) ----
alignas(8) u8 g_pe64_msvcp120_cout_sb_buf[128] = {0};
alignas(8) u8 g_pe64_msvcp120_cerr_sb_buf[128] = {0};
alignas(8) u8 g_pe64_msvcp120_cout_buf[128] = {0};
alignas(8) u8 g_pe64_msvcp120_cerr_buf[128] = {0};
// run20: std::clog (rule 1068) and ctype<char>::id (rule 2604) DATA exports.
// clog is a distinct ostream over stderr WITHOUT unitbuf (unlike cerr), and
// ctype<char>::id is its own locale::id object (an 8-byte size_t on win64),
// distinct from codecvt<wchar>::id.
alignas(8) u8 g_pe64_msvcp140_clog_sb_buf[128] = {0};
alignas(8) u8 g_pe64_msvcp140_clog_buf[128] = {0};
alignas(8) u64 g_pe64_msvcp140_ctype_char_id = 0;
u64 g_pe64_msvcp120_codecvt_wchar_id = 0;
// run34: codecvt<char>::id is its own locale::id object (an 8-byte size_t
// on win64), distinct from codecvt<wchar>::id; locale::id::_Id_cnt is the
// static counter locale::id::operator size_t() draws new facet ids from.
u64 g_pe64_msvcp140_codecvt_char_id = 0;
i32 g_pe64_msvcp140_locale_id_cnt = 0;
// run53 (Spider-Man): locale::id objects for the _Mbstatet facet forms the
// game imports. Each instantiation has its own id object (8-byte size_t),
// distinct from the _WDH (msvcp120) ones.
u64 g_pe64_msvcp140_codecvt_wchar_id = 0;
u64 g_pe64_msvcp140_time_put_char_id = 0;
const u32 g_msvcp120_finf = 0x7f800000u;
const u32 g_msvcp120_fnan = 0x7fc00000u;
const u64 g_msvcp120_inf  = 0x7ff0000000000000ULL;
const u64 g_msvcp120_nan  = 0x7ff8000000000000ULL;

static void pe64_ensure_msvcp120_std_streams() {
  static bool initialized = false;
  if (initialized) return;
  initialized = true;
  const trt_msvcp140_env env = make_pe64_msvcp_env(120);
  trt_msvcp120_init_std_ostream(&env, as_va(g_pe64_msvcp120_cout_buf),
                                as_va(g_pe64_msvcp120_cout_sb_buf),
                                as_va(g_pe64_vtable_cout_sb), 0, false);
  trt_msvcp120_init_std_ostream(&env, as_va(g_pe64_msvcp120_cerr_buf),
                                as_va(g_pe64_msvcp120_cerr_sb_buf),
                                as_va(g_pe64_vtable_cerr_sb),
                                as_va(g_pe64_msvcp120_cout_buf), true);
  // Wine ios.c:16025-16026: clog is a separate ostream over another stderr
  // buffer, tied to cout, with unitbuf clear (buffered, flushed via _Osfx/tie).
  trt_msvcp120_init_std_ostream(&env, as_va(g_pe64_msvcp140_clog_buf),
                                as_va(g_pe64_msvcp140_clog_sb_buf),
                                as_va(g_pe64_vtable_cerr_sb),
                                as_va(g_pe64_msvcp120_cout_buf), false);
}

static i32 pe64_vcall_codecvt_do_in(void*, u64 self_va, u64 state_va, u64 from_va,
                                    u64 from_end_va, u64 from_next_va, u64 to_va,
                                    u64 to_end_va, u64 to_next_va);
static i32 pe64_vcall_codecvt_do_out(void*, u64 self_va, u64 state_va, u64 from_va,
                                     u64 from_end_va, u64 from_next_va, u64 to_va,
                                     u64 to_end_va, u64 to_next_va);
static void pe64_vcall_facet_incref(void*, u64 facet_va);
static u64  pe64_vcall_facet_decref(void*, u64 facet_va);
static void pe64_vcall_facet_dtor(void*, u64 facet_va);

static trt_msvcp140_env make_pe64_msvcp120_env() {
  trt_msvcp140_env env = make_pe64_msvcp_env(120);
  env.vcall_codecvt_do_in = &pe64_vcall_codecvt_do_in;
  env.vcall_codecvt_do_out = &pe64_vcall_codecvt_do_out;
  env.vcall_facet_incref = &pe64_vcall_facet_incref;
  env.vcall_facet_decref = &pe64_vcall_facet_decref;
  env.vcall_facet_dtor = &pe64_vcall_facet_dtor;
  return env;
}

static i32 TRT_GUEST_ABI msvcp_stdout_overflow(void*, i32 ch) {
  if (ch != EOF && crt_fputc(ch, &g_files[1]) == EOF) return EOF;
  return ch & 0xff;
}
static i64 TRT_GUEST_ABI msvcp_stdout_xsputn(void*, const char* ptr, i64 count) {
  if (!ptr || count <= 0) return 0;
  return (i64)crt_fwrite(ptr, 1, (u64)count, &g_files[1]);
}
static i32 TRT_GUEST_ABI msvcp_stdout_sync(void*) {
  return 0;  // synthetic console output is unbuffered
}
static i32 TRT_GUEST_ABI msvcp_stderr_overflow(void*, i32 ch) {
  if (ch != EOF && crt_fputc(ch, &g_files[2]) == EOF) return EOF;
  return ch & 0xff;
}
static i64 TRT_GUEST_ABI msvcp_stderr_xsputn(void*, const char* ptr, i64 count) {
  if (!ptr || count <= 0) return 0;
  return (i64)crt_fwrite(ptr, 1, (u64)count, &g_files[2]);
}
static i32 TRT_GUEST_ABI msvcp_stderr_sync(void*) {
  return 0;  // synthetic console output is unbuffered
}

const void* const g_pe64_vtable_cout_sb[15] = {
    reinterpret_cast<const void*>(&msvcp_sb_vector_dtor),
    reinterpret_cast<const void*>(&msvcp_sb_lock),
    reinterpret_cast<const void*>(&msvcp_sb_unlock),
    reinterpret_cast<const void*>(&msvcp_stdout_overflow),
    reinterpret_cast<const void*>(&msvcp_sb_pbackfail),
    reinterpret_cast<const void*>(&msvcp_sb_showmanyc),
    reinterpret_cast<const void*>(&msvcp_sb_underflow),
    reinterpret_cast<const void*>(&msvcp_sb_uflow),
    reinterpret_cast<const void*>(&msvcp_sb_xsgetn),
    reinterpret_cast<const void*>(&msvcp_stdout_xsputn),
    reinterpret_cast<const void*>(&msvcp_sb_seekoff),
    reinterpret_cast<const void*>(&msvcp_sb_seekpos),
    reinterpret_cast<const void*>(&msvcp_sb_setbuf),
    reinterpret_cast<const void*>(&msvcp_stdout_sync),
    reinterpret_cast<const void*>(&msvcp_sb_imbue),
};
const void* const g_pe64_vtable_cerr_sb[15] = {
    reinterpret_cast<const void*>(&msvcp_sb_vector_dtor),
    reinterpret_cast<const void*>(&msvcp_sb_lock),
    reinterpret_cast<const void*>(&msvcp_sb_unlock),
    reinterpret_cast<const void*>(&msvcp_stderr_overflow),
    reinterpret_cast<const void*>(&msvcp_sb_pbackfail),
    reinterpret_cast<const void*>(&msvcp_sb_showmanyc),
    reinterpret_cast<const void*>(&msvcp_sb_underflow),
    reinterpret_cast<const void*>(&msvcp_sb_uflow),
    reinterpret_cast<const void*>(&msvcp_sb_xsgetn),
    reinterpret_cast<const void*>(&msvcp_stderr_xsputn),
    reinterpret_cast<const void*>(&msvcp_sb_seekoff),
    reinterpret_cast<const void*>(&msvcp_sb_seekpos),
    reinterpret_cast<const void*>(&msvcp_sb_setbuf),
    reinterpret_cast<const void*>(&msvcp_stderr_sync),
    reinterpret_cast<const void*>(&msvcp_sb_imbue),
};

static u8 TRT_GUEST_ABI msvcp_uncaught_exception(void) {
  return trt_msvcp120_uncaught_exception() ? 1u : 0u;
}
static i32 TRT_GUEST_ABI msvcp120_sb_sgetc(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp_env(120);
  return trt_msvcp120_streambuf_sgetc(&env, as_va(self));
}
static i32 TRT_GUEST_ABI msvcp120_sb_sbumpc(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp_env(120);
  return trt_msvcp120_streambuf_sbumpc(&env, as_va(self));
}
static i32 TRT_GUEST_ABI msvcp_sb_snextc(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp_env(120);
  return trt_msvcp120_streambuf_snextc(&env, as_va(self));
}
static i64 TRT_GUEST_ABI msvcp_sb_sgetn(void* self, char* dst, i64 count) {
  const trt_msvcp140_env env = make_pe64_msvcp_env(120);
  return trt_msvcp120_streambuf_sgetn(&env, as_va(self), as_va(dst), count);
}
static char TRT_GUEST_ABI msvcp120_basic_ios_widen(void* self, char ch) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  return (char)trt_msvcp120_basic_ios_widen(&env, as_va(self), (u8)ch);
}
static void TRT_GUEST_ABI msvcp120_basic_istream_vbase_dtor(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  trt_msvcp120_basic_istream_vbase_dtor(&env, as_va(self));
}
static u8 TRT_GUEST_ABI msvcp120_basic_istream_ipfx(void* self, u8 noskip) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  return trt_msvcp120_basic_istream_ipfx(&env, as_va(self), noskip != 0) ? 1u : 0u;
}
static i32 TRT_GUEST_ABI msvcp120_basic_istream_get(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  return trt_msvcp120_basic_istream_get(&env, as_va(self));
}
static void* TRT_GUEST_ABI msvcp120_basic_istream_read_float(void* self, float* v) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  return as_ptr(trt_msvcp120_basic_istream_read_float(&env, as_va(self), as_va(v)));
}
static void* TRT_GUEST_ABI msvcp120_basic_istream_read_double(void* self, double* v) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  return as_ptr(trt_msvcp120_basic_istream_read_double(&env, as_va(self), as_va(v)));
}
static void* TRT_GUEST_ABI msvcp120_basic_ostream_put(void* self, char ch) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  return as_ptr(trt_msvcp120_basic_ostream_put(&env, as_va(self), (u8)ch));
}
static void* TRT_GUEST_ABI msvcp120_basic_ostream_tellp(void* self, void* ret) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  return as_ptr(trt_msvcp120_basic_ostream_tellp(&env, as_va(self), as_va(ret)));
}
static void* TRT_GUEST_ABI msvcp120_basic_ostream_print_ushort(void* self, u16 val) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  return as_ptr(trt_msvcp120_basic_ostream_print_ulong(&env, as_va(self), (u32)val));
}
static void* TRT_GUEST_ABI msvcp120_basic_ostream_print_uint(void* self, u32 val) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  return as_ptr(trt_msvcp120_basic_ostream_print_ulong(&env, as_va(self), val));
}

// basic_istream<char>::operator>>(int&): signed twin of the unsigned
// reader (msvcp120_basic_istream_read_uint in the core inc).
static void* TRT_GUEST_ABI msvcp120_basic_istream_read_int(void* self, void* dst) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  return as_ptr(trt_msvcp120_basic_istream_read_int(&env, as_va(self), as_va(dst)));
}
static void* TRT_GUEST_ABI msvcp120_basic_ostream_print_bool(void* self, u8 val) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  return as_ptr(trt_msvcp120_basic_ostream_print_bool(&env, as_va(self), val != 0));
}
static void* TRT_GUEST_ABI msvcp120_basic_ostream_print_func_ostream(void* self, void* pfunc) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  return as_ptr(trt_msvcp120_basic_ostream_print_func_ostream(&env, as_va(self), as_va(pfunc)));
}
static void* TRT_GUEST_ABI msvcp120_yarn_assign_cstr(void* self, const char* str) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  return as_ptr(trt_msvcp120_yarn_assign_cstr(&env, as_va(self), as_va(str)));
}
static void TRT_GUEST_ABI msvcp120_locale_facet_incref(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  trt_msvcp120_locale_facet_incref(&env, as_va(self));
}
static void* TRT_GUEST_ABI msvcp120_locale_facet_decref(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  return as_ptr(trt_msvcp120_locale_facet_decref(&env, as_va(self)));
}
static void* TRT_GUEST_ABI msvcp120_locimp_vector_dtor(void* self, u32 flags) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  trt_msvcp120_locimp_dtor(&env, as_va(self));
  if (flags & 1u) crt_free(self);
  return self;
}
static void* TRT_GUEST_ABI msvcp120_locimp_new_copy(const void* copy) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  return as_ptr(trt_msvcp120_locimp_new_copy(&env, as_va(copy)));
}
static void TRT_GUEST_ABI msvcp120_locimp_addfac(void* locimp, void* facet, u64 id) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  trt_msvcp120_locimp_addfac(&env, as_va(locimp), as_va(facet), id);
}
static void* TRT_GUEST_ABI msvcp120_codecvt_wchar_ctor(void* self, u64 refs) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  return as_ptr(trt_msvcp120_codecvt_wchar_ctor(&env, as_va(self), refs));
}
static void* TRT_GUEST_ABI msvcp120_codecvt_wchar_vector_dtor(void* self, u32 flags) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  trt_msvcp120_codecvt_wchar_dtor(&env, as_va(self));
  if (flags & 1u) crt_free(self);
  return self;
}
static void* TRT_GUEST_ABI msvcp120_codecvt_base_vector_dtor(void* self, u32 flags) {
  if (flags & 1u) crt_free(self);
  return self;
}
static u64 TRT_GUEST_ABI msvcp120_codecvt_wchar_getcat(void** pfacet, const void* loc) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  return trt_msvcp120_codecvt_wchar_getcat(&env, as_va(pfacet), as_va(loc));
}
static u8 TRT_GUEST_ABI msvcp120_codecvt_do_always_noconv(const void*) { return 0; }
static i32 TRT_GUEST_ABI msvcp120_codecvt_base_do_max_length(const void*) { return 1; }
static i32 TRT_GUEST_ABI msvcp120_codecvt_base_do_encoding(const void*) { return 1; }
static i32 TRT_GUEST_ABI msvcp120_codecvt_wchar_do_max_length(const void*) { return 5; }
static i32 TRT_GUEST_ABI msvcp120_codecvt_wchar_do_encoding(const void*) { return 0; }
static i32 TRT_GUEST_ABI msvcp120_codecvt_wchar_do_in(const void* self, void* state,
                                                      const char* from, const char* from_end,
                                                      const char** from_next, u16* to,
                                                      u16* to_end, u16** to_next) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  return trt_msvcp120_codecvt_wchar_do_in(&env, as_va(self), as_va(state), as_va(from),
                                          as_va(from_end), as_va(from_next), as_va(to),
                                          as_va(to_end), as_va(to_next));
}
static i32 TRT_GUEST_ABI msvcp120_codecvt_wchar_do_out(const void* self, void* state,
                                                       const u16* from, const u16* from_end,
                                                       const u16** from_next, char* to,
                                                       char* to_end, char** to_next) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  return trt_msvcp120_codecvt_wchar_do_out(&env, as_va(self), as_va(state), as_va(from),
                                           as_va(from_end), as_va(from_next), as_va(to),
                                           as_va(to_end), as_va(to_next));
}
static i32 TRT_GUEST_ABI msvcp120_codecvt_wchar_do_unshift(const void*, void*, char* to, char*,
                                                           char** to_next) {
  if (to_next) *to_next = to;
  return 0;
}
static i32 TRT_GUEST_ABI msvcp120_codecvt_wchar_do_length(const void* self, void* state,
                                                          const char* from, const char* from_end,
                                                          u64 max_chars) {
  if (!from || !from_end || from_end <= from || max_chars == 0) return 0;
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  u64 count = max_chars;
  if (count > 256) count = 256;
  u16 scratch[256];
  const char* fn = from;
  u16* tn = scratch;
  trt_msvcp120_codecvt_wchar_do_in(&env, as_va(self), as_va(state), as_va(from),
                                   as_va(from_end), as_va(&fn), as_va(scratch),
                                   as_va(scratch + count), as_va(&tn));
  return (i32)(fn - from);
}
static i32 TRT_GUEST_ABI msvcp120_codecvt_wchar_in(const void* self, void* state,
                                                   const char* from, const char* from_end,
                                                   const char** from_next, u16* to,
                                                   u16* to_end, u16** to_next) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  return trt_msvcp120_codecvt_wchar_in(&env, as_va(self), as_va(state), as_va(from),
                                       as_va(from_end), as_va(from_next), as_va(to),
                                       as_va(to_end), as_va(to_next));
}
static i32 TRT_GUEST_ABI msvcp120_codecvt_wchar_out(const void* self, void* state,
                                                    const u16* from, const u16* from_end,
                                                    const u16** from_next, char* to,
                                                    char* to_end, char** to_next) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  return trt_msvcp120_codecvt_wchar_out(&env, as_va(self), as_va(state), as_va(from),
                                        as_va(from_end), as_va(from_next), as_va(to),
                                        as_va(to_end), as_va(to_next));
}

const void* const g_pe64_vtable_locimp[3] = {
    reinterpret_cast<const void*>(&msvcp120_locimp_vector_dtor),
    reinterpret_cast<const void*>(&msvcp120_locale_facet_incref),
    reinterpret_cast<const void*>(&msvcp120_locale_facet_decref),
};
const void* const g_pe64_vtable_codecvt_base[6] = {
    reinterpret_cast<const void*>(&msvcp120_codecvt_base_vector_dtor),
    reinterpret_cast<const void*>(&msvcp120_locale_facet_incref),
    reinterpret_cast<const void*>(&msvcp120_locale_facet_decref),
    reinterpret_cast<const void*>(&msvcp120_codecvt_do_always_noconv),
    reinterpret_cast<const void*>(&msvcp120_codecvt_base_do_max_length),
    reinterpret_cast<const void*>(&msvcp120_codecvt_base_do_encoding),
};
const void* const g_pe64_vtable_codecvt_wchar[10] = {
    reinterpret_cast<const void*>(&msvcp120_codecvt_wchar_vector_dtor),
    reinterpret_cast<const void*>(&msvcp120_locale_facet_incref),
    reinterpret_cast<const void*>(&msvcp120_locale_facet_decref),
    reinterpret_cast<const void*>(&msvcp120_codecvt_do_always_noconv),
    reinterpret_cast<const void*>(&msvcp120_codecvt_wchar_do_max_length),
    reinterpret_cast<const void*>(&msvcp120_codecvt_wchar_do_encoding),
    reinterpret_cast<const void*>(&msvcp120_codecvt_wchar_do_in),
    reinterpret_cast<const void*>(&msvcp120_codecvt_wchar_do_out),
    reinterpret_cast<const void*>(&msvcp120_codecvt_wchar_do_unshift),
    reinterpret_cast<const void*>(&msvcp120_codecvt_wchar_do_length),
};
// codecvt<char> (run34): char is the identity conversion, so the facet is a
// bare locale::facet over this vtable -- no _Cvtvec, no conversion buffer.
// do_always_noconv / do_max_length / do_encoding all answer 1; do_in/do_out
// are the existing noconv adapters (return 3, next pointers unchanged);
// do_unshift answers ok with *to_next = to; do_length clamps to the input
// length. (Wine dlls/msvcp90/locale.c codecvt_char_do_*.)
const void* const g_pe64_vtable_codecvt_char[10] = {
    reinterpret_cast<const void*>(&msvcp120_codecvt_base_vector_dtor),
    reinterpret_cast<const void*>(&msvcp120_locale_facet_incref),
    reinterpret_cast<const void*>(&msvcp120_locale_facet_decref),
    reinterpret_cast<const void*>(&msvcp_codecvt_char_do_always_noconv),
    reinterpret_cast<const void*>(&msvcp_codecvt_char_do_max_length),
    reinterpret_cast<const void*>(&msvcp_codecvt_char_do_encoding),
    reinterpret_cast<const void*>(&msvcp_codecvt_in),
    reinterpret_cast<const void*>(&msvcp_codecvt_out),
    reinterpret_cast<const void*>(&msvcp_codecvt_char_do_unshift),
    reinterpret_cast<const void*>(&msvcp_codecvt_char_do_length),
};

// locale::facet vector deleting dtor: a base facet holds no heap state,
// so destroying in place is a no-op; flags&1 frees (the deleting-dtor
// contract, same as the codecvt vector dtors above). The free is done
// here, not by the caller: facet_decref_destroy calls this slot and does
// not free again when the vcall is set.
static void* TRT_GUEST_ABI msvcp120_locale_facet_vector_dtor(void* self, u32 flags) {
  if (flags & 1u) crt_free(self);
  return self;
}

// locale::facet vtable (3 slots: vector dtor, _Incref, _Decref) and the
// _Facet_base vtable (1 slot: vector dtor only). Layout matches the
// codecvt vtables above (slots 0-2 are the facet base virtuals).
const void* const g_pe64_vtable_facet[3] = {
    reinterpret_cast<const void*>(&msvcp120_locale_facet_vector_dtor),
    reinterpret_cast<const void*>(&msvcp120_locale_facet_incref),
    reinterpret_cast<const void*>(&msvcp120_locale_facet_decref),
};
const void* const g_pe64_vtable_facet_base[1] = {
    reinterpret_cast<const void*>(&msvcp120_locale_facet_vector_dtor),
};

// locale::facet ctor: sets the vptr to the base facet vtable and the ref
// count (facet is 16 bytes: vptr at 0, refs i32 at 8).
static void* TRT_GUEST_ABI msvcp_locale_facet_ctor(void* self, u64 refs) {
  if (!self) return nullptr;
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  const u64 self_va = as_va(self);
  env.write_ptr(env.user, self_va, (u64)g_pe64_vtable_facet);
  env.write_i32(env.user, self_va + off.facet_refs, (i32)refs);
  return self;
}

static i32 pe64_vcall_codecvt_do_in(void*, u64 self_va, u64 state_va, u64 from_va,
                                    u64 from_end_va, u64 from_next_va, u64 to_va,
                                    u64 to_end_va, u64 to_next_va) {
  if (self_va) {
    const u64 vptr = pe64_read_ptr(nullptr, self_va);
    if (vptr && vptr != reinterpret_cast<uintptr_t>(g_pe64_vtable_codecvt_wchar)) {
      const u64 fn = pe64_read_ptr(nullptr, vptr + 6u * sizeof(void*));
      if (fn && fn != reinterpret_cast<uintptr_t>(&msvcp120_codecvt_wchar_do_in)) {
        return reinterpret_cast<i32(TRT_GUEST_ABI*)(u64, u64, u64, u64, u64, u64, u64, u64)>(
            static_cast<uintptr_t>(fn))(self_va, state_va, from_va, from_end_va,
                                        from_next_va, to_va, to_end_va, to_next_va);
      }
    }
  }
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  return trt_msvcp120_codecvt_wchar_do_in(&env, self_va, state_va, from_va, from_end_va,
                                          from_next_va, to_va, to_end_va, to_next_va);
}
static i32 pe64_vcall_codecvt_do_out(void*, u64 self_va, u64 state_va, u64 from_va,
                                     u64 from_end_va, u64 from_next_va, u64 to_va,
                                     u64 to_end_va, u64 to_next_va) {
  if (self_va) {
    const u64 vptr = pe64_read_ptr(nullptr, self_va);
    if (vptr && vptr != reinterpret_cast<uintptr_t>(g_pe64_vtable_codecvt_wchar)) {
      const u64 fn = pe64_read_ptr(nullptr, vptr + 7u * sizeof(void*));
      if (fn && fn != reinterpret_cast<uintptr_t>(&msvcp120_codecvt_wchar_do_out)) {
        return reinterpret_cast<i32(TRT_GUEST_ABI*)(u64, u64, u64, u64, u64, u64, u64, u64)>(
            static_cast<uintptr_t>(fn))(self_va, state_va, from_va, from_end_va,
                                        from_next_va, to_va, to_end_va, to_next_va);
      }
    }
  }
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  return trt_msvcp120_codecvt_wchar_do_out(&env, self_va, state_va, from_va, from_end_va,
                                           from_next_va, to_va, to_end_va, to_next_va);
}
static void pe64_vcall_facet_incref(void*, u64 facet_va) {
  if (facet_va) {
    const u64 vptr = pe64_read_ptr(nullptr, facet_va);
    const u64 fn = vptr ? pe64_read_ptr(nullptr, vptr + sizeof(void*)) : 0;
    if (fn && fn != reinterpret_cast<uintptr_t>(&msvcp120_locale_facet_incref)) {
      reinterpret_cast<void(TRT_GUEST_ABI*)(u64)>(static_cast<uintptr_t>(fn))(facet_va);
      return;
    }
  }
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  trt_msvcp120_locale_facet_incref(&env, facet_va);
}
static u64 pe64_vcall_facet_decref(void*, u64 facet_va) {
  if (facet_va) {
    const u64 vptr = pe64_read_ptr(nullptr, facet_va);
    const u64 fn = vptr ? pe64_read_ptr(nullptr, vptr + 2u * sizeof(void*)) : 0;
    if (fn && fn != reinterpret_cast<uintptr_t>(&msvcp120_locale_facet_decref)) {
      return reinterpret_cast<u64(TRT_GUEST_ABI*)(u64)>(static_cast<uintptr_t>(fn))(facet_va);
    }
  }
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  return trt_msvcp120_locale_facet_decref(&env, facet_va);
}
static void pe64_vcall_facet_dtor(void*, u64 facet_va) {
  if (!facet_va) return;
  const u64 vptr = pe64_read_ptr(nullptr, facet_va);
  const u64 fn = vptr ? pe64_read_ptr(nullptr, vptr) : 0;
  if (fn) {
    reinterpret_cast<void*(TRT_GUEST_ABI*)(u64, u32)>(static_cast<uintptr_t>(fn))(facet_va, 1u);
    return;
  }
  crt_free(as_ptr(facet_va));
}

}  // namespace

extern "C" void trt_msvcp140_pe64_mtx_lock(u64 key_va) {
  pe64_mtx_lock(nullptr, key_va);
}
extern "C" void trt_msvcp140_pe64_mtx_unlock(u64 key_va) {
  pe64_mtx_unlock(nullptr, key_va);
}
extern "C" void trt_msvcp140_pe64_mtx_destroy(u64 key_va) {
  pe64_mtx_destroy(nullptr, key_va);
}

// Wine dlls/msvcp90/misc.c:852-906 + msvcp_main.c:175-202 @ 42c95e676ec8
static void TRT_GUEST_ABI msvcp_cnd_init_in_situ(void* cnd) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  trt_msvcp140_cnd_init_in_situ(&env, &g_pe64_msvcp_cnd, as_va(cnd));
}
static void TRT_GUEST_ABI msvcp_cnd_destroy_in_situ(void* cnd) {
  trt_msvcp140_cnd_destroy_in_situ(&g_pe64_msvcp_cnd, as_va(cnd));
}
static int TRT_GUEST_ABI msvcp_cnd_wait(void* cnd, void* mtx) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_cnd_wait(&env, &g_pe64_msvcp_cnd, &pe64_mtx_find,
                               as_va(cnd), as_va(mtx));
}
static int TRT_GUEST_ABI msvcp_cnd_timedwait(void* cnd, void* mtx, const void* xt) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_cnd_timedwait(&env, &g_pe64_msvcp_cnd, &pe64_mtx_find,
                                    as_va(cnd), as_va(mtx), as_va(xt));
}
static int TRT_GUEST_ABI msvcp_cnd_signal(void* cnd) {
  return trt_msvcp140_cnd_signal(&g_pe64_msvcp_cnd, as_va(cnd));
}
static int TRT_GUEST_ABI msvcp_cnd_broadcast(void* cnd) {
  return trt_msvcp140_cnd_broadcast(&g_pe64_msvcp_cnd, as_va(cnd));
}

// Wine msvcp_main.c:203 (_Cnd_do_broadcast_at_thread_exit) is called from the
// DLL_THREAD_DETACH path. Tiramisu's equivalent is
// bridge_thread.cpp:notify_thread_exit_once(), which already runs the guest
// DLL_THREAD_DETACH notifications and FLS callbacks for an exiting thread.
extern "C" void trt_msvcp140_cnd_thread_exit(void) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  trt_msvcp140_cnd_do_broadcast_at_thread_exit(&env, &g_pe64_msvcp_cnd);
}

static void* TRT_GUEST_ABI msvcp__Fiopen(const char* filename, i32 mode,
                                         i32 shflag) {
  (void)shflag;
  char fmode[8];
  if (!trt_msvcp140_fiopen_mode(mode, fmode)) {
    static bool logged = false;
    if (!logged) {
      logged = true;
      trt_core_log("msvcp140: _Fiopen unsupported mode bits");
    }
    return nullptr;
  }
  return crt_fopen(filename, fmode);
}

static void TRT_GUEST_ABI msvcp__Xbad_function_call(void) {
  trt_core_log("msvcp140: _Xbad_function_call() invoked");
  crt_abort();
}

// ---- Nebula (run 18): MSVCP140 chrono clock --------------------------------
// std::chrono::steady_clock::now() is implemented inline in the guest and
// calls these two MSVCP140 exports. On 0.2.45.0 both were NAMED GAPs, so the
// dynamic synthesizer answered 0 for _Query_perf_frequency; the guest then
// divided by that frequency and faulted 0xc0000094 (divide by zero) at
// NebulaD11.exe+0x1aac, 0 presents, last_api QueryPerformanceCounter, with
// _Query_perf_frequency/_Query_perf_counter as the final two API events.
// The frequency MUST be nonzero and MUST match the kernel32 QPC source
// (1e9 ns ticks, CLOCK_MONOTONIC) so deltas agree with QueryPerformanceCounter.
extern "C" i64 TRT_GUEST_ABI trt_msvcp_query_perf_counter(void) {
  i64 value = 0;
  trt_QueryPerformanceCounter(&value);
  return value;
}
extern "C" i64 TRT_GUEST_ABI trt_msvcp_query_perf_frequency(void) {
  i64 value = 0;
  trt_QueryPerformanceFrequency(&value);
  return value;
}

// ---- run20: Concurrency Runtime details (15 exported adapters) --------------
// ?GetCurrentThreadId@platform@details@Concurrency@@YAJXZ: Wine forwards this to
// kernel32!GetCurrentThreadId, so the guest gets the tid it already knows.
static u32 TRT_GUEST_ABI msvcp_concrt_get_current_thread_id(void) {
  return trt_GetCurrentThreadId();
}
// ??0task_continuation_context@Concurrency@@AEAA@XZ (Wine details.c): an empty
// continuation context - the continuation runs wherever the predecessor ended.
static void* TRT_GUEST_ABI msvcp_concrt_task_continuation_context_ctor(void* self) {
  if (self) memset(self, 0, kTaskContinuationContextSize);
  return self;
}
static void TRT_GUEST_ABI msvcp_concrt_context_callback_capture(void* self) {
  concrt_ctx_capture(as_va(self));
}
static void TRT_GUEST_ABI msvcp_concrt_context_callback_reset(void* self) {
  concrt_ctx_reset(as_va(self));
}
// ?_CallInContext@_ContextCallback@details@Concurrency@@QEBAXV?$function@$$A6AXXZ@std@@_N@Z
// The trailing bool is unused by Wine's implementation too (it only chooses the
// STA fast path we do not have).
static void TRT_GUEST_ABI msvcp_concrt_context_callback_call_in_context(
    void* self, void* func, u8 unknown) {
  (void)unknown;
  concrt_call_std_function(as_va(self), as_va(func));
}
static void TRT_GUEST_ABI msvcp_concrt_report_unhandled_error(void* self) {
  concrt_report_unhandled_error(as_va(self));
}
static void TRT_GUEST_ABI msvcp_concrt_report_unobserved_exception(void) {
  concrt_report_unobserved_exception();
}
static void TRT_GUEST_ABI msvcp_concrt_log_cancel_task(void* self) {
  concrt_task_event_log(as_va(self));
}
static void TRT_GUEST_ABI msvcp_concrt_log_schedule_task(void* self, u8 continuation) {
  (void)continuation;
  concrt_task_event_log(as_va(self));
}
static void TRT_GUEST_ABI msvcp_concrt_log_task_completed(void* self) {
  concrt_task_event_log(as_va(self));
}
static void TRT_GUEST_ABI msvcp_concrt_log_task_execution_completed(void* self) {
  concrt_task_event_log(as_va(self));
}
static void TRT_GUEST_ABI msvcp_concrt_log_work_item_completed(void* self) {
  concrt_task_event_log(as_va(self));
}
static void TRT_GUEST_ABI msvcp_concrt_log_work_item_started(void* self) {
  concrt_task_event_log(as_va(self));
}
static i32 TRT_GUEST_ABI msvcp_concrt_schedule_chore(void* chore) {
  return concrt_schedule_chore(as_va(chore));
}
static void TRT_GUEST_ABI msvcp_concrt_release_chore(void* chore) {
  concrt_release_chore(as_va(chore));
}

// ---- run53 (Spider-Man): MSVCP140 thread/mutex/once/error primitives ----
// Marvels Spider-Man Remastered (0.2.51.0) exits code 1 after 8s / 0 presents
// (exit_caller Spider-Man.exe+0x3685fb9, last_api GetProcAddress) with 46
// missing imports. The thread/mutex set below is the fatal core: std::mutex,
// std::thread and std::call_once during engine init call these directly, and
// the shared stub thunk returns garbage, so init fails and the game exits(1)
// from its own code. Implemented for real on the existing host tables
// (pe64_mtx_*, g_pe64_msvcp_cnd, trt_CreateThread); the locale/iostream half
// of the batch is aliases to implementations that already exist (see the
// run53 table entries below).
//
// _Mtx_t is a pointer to an opaque _Mtx_internal_imp_t (Wine msvcp90 msvcp.h:
// {DWORD flags; CRITICAL_SECTION cs; DWORD thread_id; DWORD count}). The
// bridge never reads the contents: pe64_mtx_lock keys the host recursive
// mutex off the guest VA, so _Mtx_init only needs a unique, stable guest-side
// allocation (64 bytes covers the Wine layout).
static void TRT_GUEST_ABI msvcp_mtx_init_in_situ(void* mtx, i32 type) {
  (void)mtx;
  (void)type;
  // No-op: the host table creates the mutex lazily on first lock, keyed by
  // the object VA. A real init returns nothing (void).
}
static i32 TRT_GUEST_ABI msvcp_mtx_init(void* mtx_slot, i32 type) {
  (void)type;
  if (!mtx_slot) return 4;  // _Thrd_error
  const u64 obj_va = pe64_alloc(nullptr, 64);
  if (!obj_va) return 4;
  *static_cast<void**>(mtx_slot) =
      reinterpret_cast<void*>(static_cast<uintptr_t>(obj_va));
  return 0;  // _Thrd_success
}
static void TRT_GUEST_ABI msvcp_mtx_destroy_in_situ(void* mtx) {
  if (!mtx) return;
  pe64_mtx_destroy(nullptr, as_va(mtx));
}
static void TRT_GUEST_ABI msvcp_mtx_destroy(void* mtx_slot) {
  if (!mtx_slot) return;
  void* obj = *static_cast<void**>(mtx_slot);
  if (obj) pe64_mtx_destroy(nullptr, as_va(obj));
  // Deliberately NOT pe64_free: _Mtx_destroy must pair with _Mtx_init, but a
  // game that destroys an in-situ mutex through this entry would free memory
  // it owns. The 64-byte allocation leaks per destroyed heap mutex instead; a
  // session creates a bounded number of them.
  *static_cast<void**>(mtx_slot) = nullptr;
}
static i32 TRT_GUEST_ABI msvcp_mtx_current_owns(void* mtx) {
  if (!mtx) return 0;
  return pe64_mtx_current_owns(nullptr, as_va(mtx));
}
static i32 TRT_GUEST_ABI msvcp_cnd_init(void* cnd_slot) {
  if (!cnd_slot) return 4;  // _Thrd_error
  const u64 obj_va = pe64_alloc(nullptr, 8);
  if (!obj_va) return 4;
  *static_cast<void**>(cnd_slot) =
      reinterpret_cast<void*>(static_cast<uintptr_t>(obj_va));
  // init_in_situ writes into the OBJECT storage (not the slot), which is why
  // the heap form needs its own allocation rather than reusing the slot.
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  trt_msvcp140_cnd_init_in_situ(&env, &g_pe64_msvcp_cnd, obj_va);
  return 0;  // _Thrd_success
}
static void TRT_GUEST_ABI msvcp_cnd_destroy(void* cnd_slot) {
  if (!cnd_slot) return;
  void* obj = *static_cast<void**>(cnd_slot);
  if (obj) trt_msvcp140_cnd_destroy_in_situ(&g_pe64_msvcp_cnd, as_va(obj));
  *static_cast<void**>(cnd_slot) = nullptr;
}
static i32 TRT_GUEST_ABI msvcp_thrd_start(void* thr_slot, void* func, void* arg) {
  if (!thr_slot || !func) return 4;  // _Thrd_error
  // _Thrd_t is a guest thread HANDLE; trt_CreateThread spawns the host thread
  // whose trampoline runs the guest start routine (cdecl int(void*) == the
  // Win64 ABI on x64, so no adapter is needed).
  const u64 h = trt_CreateThread(nullptr, nullptr, func, arg, 0, nullptr);
  if (!h) return 4;
  *static_cast<void**>(thr_slot) =
      reinterpret_cast<void*>(static_cast<uintptr_t>(h));
  return 0;  // _Thrd_success
}
static void TRT_GUEST_ABI msvcp_thrd_detach(void* thr) {
  if (!thr) return;
  trt_CloseHandle(thr);
}
static u32 TRT_GUEST_ABI msvcp_thrd_hardware_concurrency() {
  const unsigned n = std::thread::hardware_concurrency();
  return n ? (u32)n : 1u;
}
static void TRT_GUEST_ABI msvcp_thrd_yield() { std::this_thread::yield(); }

// Shared-pointer spin lock (MSVC xmemory): one global lock, no arguments. A
// std::mutex is the honest equivalent of the CRT's spin lock here (the game
// never locks it twice without unlocking, same as the real CRT).
static std::mutex g_msvcp_shared_ptr_spin_mu;
static void TRT_GUEST_ABI msvcp_lock_shared_ptr_spin_lock() {
  g_msvcp_shared_ptr_spin_mu.lock();
}
static void TRT_GUEST_ABI msvcp_unlock_shared_ptr_spin_lock() {
  g_msvcp_shared_ptr_spin_mu.unlock();
}

// _Execute_once: MSVC _Once_flag (xthreads.h / Wine msvcp90 msvcp.h) is
// { _Mtx_t _Mtx; int _Done; } — the mutex is heap-allocated by _Mtx_init in
// the once_flag ctor, but a constexpr-constructed flag starts with a null
// _Mtx, so the first call lazily installs one under a host lock (the same
// lazy-init the CRT does with an interlocked exchange). The callback is guest
// code: invoke it through trt_call_guest (images.h), never as a host pointer.
struct msvcp_once_flag {
  void* mtx;  // _Mtx_t
  i32 done;
};
static i32 TRT_GUEST_ABI msvcp_execute_once(void* flag, void* func, void* arg) {
  if (!flag || !func) return 4;  // _Thrd_error
  auto* f = static_cast<msvcp_once_flag*>(flag);
  if (!f->mtx) {
    static std::mutex g_execute_once_init_mu;
    std::lock_guard<std::mutex> lk(g_execute_once_init_mu);
    if (!f->mtx) {
      void* fresh = nullptr;
      if (msvcp_mtx_init(&fresh, 0) != 0) return 4;
      f->mtx = fresh;
    }
  }
  pe64_mtx_lock(nullptr, as_va(f->mtx));
  if (!f->done) {
    trt_call_guest(func, as_va(arg), 0, 0, 0);
    f->done = 1;
  }
  pe64_mtx_unlock(nullptr, as_va(f->mtx));
  return 0;  // _Thrd_success
}

// Error-code maps (MSVC <system_error>).
static i32 TRT_GUEST_ABI msvcp_winerror_map(i32 err) {
  // Maps a Win32 error to the std::errc value _Winerror_map returns (MSVC
  // system_error.cpp). Default is the input unchanged.
  switch (err) {
    case 2:   // ERROR_FILE_NOT_FOUND
    case 3:   // ERROR_PATH_NOT_FOUND
      return 2;   // errc::no_such_file_or_directory
    case 5:   // ERROR_ACCESS_DENIED
      return 13;  // errc::permission_denied
    case 8:   // ERROR_NOT_ENOUGH_MEMORY
      return 12;  // errc::not_enough_memory
    case 17:  // ERROR_ALREADY_EXISTS
    case 80:  // ERROR_FILE_EXISTS
    case 183:  // ERROR_ALREADY_EXISTS
      return 17;  // errc::file_exists
    case 32:   // ERROR_SHARING_VIOLATION
      return 13;  // errc::permission_denied (closest errc)
    case 87:   // ERROR_INVALID_PARAMETER
    case 123:  // ERROR_INVALID_NAME
      return 22;  // errc::invalid_argument
    case 206:  // ERROR_FILENAME_EXCED_RANGE
      return 36;  // errc::filename_too_long
    case 267:  // ERROR_DIRECTORY
      return 20;  // errc::not_a_directory
    default:
      return err;
  }
}
static const char* TRT_GUEST_ABI msvcp_syserror_map(i32 err) {
  // _Syserror_map returns the strerror text for an errno. The string must
  // live in guest-readable memory: strerror's host buffer is not guest-mapped,
  // so copy it into a pe64_alloc'd buffer once per errno and cache it.
  static std::mutex g_syserror_mu;
  static std::unordered_map<int, u64> g_syserror_cache;
  std::lock_guard<std::mutex> lk(g_syserror_mu);
  auto it = g_syserror_cache.find(err);
  if (it != g_syserror_cache.end())
    return static_cast<const char*>(as_ptr(it->second));
  const char* msg = strerror(err);
  if (!msg || !msg[0]) msg = "Unknown error";
  const size_t len = strlen(msg);
  const u64 va = pe64_alloc(nullptr, len + 1);
  if (!va) return nullptr;
  memcpy(as_ptr(va), msg, len + 1);
  g_syserror_cache[err] = va;
  return static_cast<const char*>(as_ptr(va));
}
static u32 TRT_GUEST_ABI msvcp_winerror_message(u32 err, char* buf, u32 len) {
  // _Winerror_message(err, buf, len): formats the Win32 error text into the
  // guest buffer, returns the message length (not counting the null). Small
  // built-in table for the errors games hit; anything else gets a generic
  // "Unknown error %u" text.
  if (!buf || len == 0) return 0;
  const char* msg = nullptr;
  switch (err) {
    case 0: msg = "The operation completed successfully."; break;
    case 2: msg = "The system cannot find the file specified."; break;
    case 3: msg = "The system cannot find the path specified."; break;
    case 5: msg = "Access is denied."; break;
    case 8: msg = "Not enough storage is available to process this command."; break;
    case 32: msg = "The process cannot access the file because it is being used by another process."; break;
    case 87: msg = "The parameter is incorrect."; break;
    case 183: msg = "Cannot create a file when that file already exists."; break;
    default: break;
  }
  char tmp[96];
  if (!msg) {
    snprintf(tmp, sizeof(tmp), "Unknown error %u", err);
    msg = tmp;
  }
  const size_t n = strlen(msg);
  const size_t copy = n < (size_t)(len - 1) ? n : (size_t)(len - 1);
  memcpy(buf, msg, copy);
  buf[copy] = '\0';
  return (u32)copy;
}
static void TRT_GUEST_ABI msvcp_throw_c_error(i32 code) {
  char buf[64];
  snprintf(buf, sizeof(buf), "msvcp140: _Throw_C_error(%d)", code);
  trt_core_log(buf);
  pe64_throw_cxx("std::_Throw_C_error", false);
}
static void TRT_GUEST_ABI msvcp_xbad_alloc() {
  trt_core_log("msvcp140: _Xbad_alloc()");
  pe64_throw_cxx("std::bad_alloc", false);
}
static i64 TRT_GUEST_ABI msvcp_xtime_get_ticks(void* xt) {
  if (!xt) return -1;
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_xtime_get_ticks(&env, as_va(xt));
}
// (msvcp120_locale_facet_decref already exists above at file scope; the
// run53 table entry reuses it — no duplicate wrapper here.)
static void* TRT_GUEST_ABI msvcp_locale_init(u8 transparent) {
  (void)transparent;
  // locale::_Init(bool): create (or return) the global C locale's _Locimp.
  // The bool selects a transparent locale; Tiramisu only has the one global
  // locale, so this is _Getgloballocale.
  return msvcp_locale_getgloballocale();
}
static u64 TRT_GUEST_ABI msvcp_locale_id_op(void* self) {
  // locale::id::operator size_t(): the id object is one size_t; 0 means "not
  // yet assigned" — draw the next id from locale::id::_Id_cnt (the registered
  // DATA export) under a host lock, store it, return it. Mirrors MSVC's
  // lazy assignment (first id is 1).
  if (!self) return 0;
  static std::mutex g_locale_id_mu;
  const u64 va = as_va(self);
  u64 id = (u64)pe64_read_i64(nullptr, va);
  if (id == 0) {
    std::lock_guard<std::mutex> lk(g_locale_id_mu);
    id = (u64)pe64_read_i64(nullptr, va);
    if (id == 0) {
      id = (u64)++g_pe64_msvcp140_locale_id_cnt;
      pe64_write_i64(nullptr, va, (i64)id);
    }
  }
  return id;
}
static void TRT_GUEST_ABI msvcp_setw_func(void* ios_base, i64 w) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  trt_msvcp140_setw_apply(&env, as_va(ios_base), w);
}
static void* TRT_GUEST_ABI msvcp_setw(void* ret, i64 w) {
  // setw: same _Smanip shape as setprecision (ret+0 = apply fn, ret+8 = value).
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_setprecision(
      &env, as_va(ret),
      as_va(reinterpret_cast<const void*>(&msvcp_setw_func)), w));
}
static void* TRT_GUEST_ABI msvcp_ios_base_getloc(void* self, void* ret) {
  // ios_base::getloc: mirrors msvcp_sb_getloc; the locale lives at ib_loc.
  if (!ret) return nullptr;
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  const u64 loc_va = self ? pe64_read_ptr(nullptr, as_va(self) + off.ib_loc) : 0;
  if (loc_va) {
    memcpy(ret, as_ptr(loc_va), off.loc_size);
  } else {
    memset(ret, 0, off.loc_size);
  }
  return ret;
}

// basic_ios<char>::imbue: stores a copy of the new locale in the ios_base
// (a fresh guest allocation, so it never aliases the caller's locale),
// updates the streambuf's locale via pubimbue, and returns the previous
// locale by value. The previous locale object is intentionally not freed:
// it may be the shared global locale, and imbue is rare enough that the
// one-object leak per call is the safe trade.
static void* TRT_GUEST_ABI msvcp_basic_ios_imbue(void* self, void* ret, const void* loc) {
  if (!ret) return nullptr;
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  const u64 self_va = as_va(self);
  const u64 old_loc_va = self_va ? env.read_ptr(env.user, self_va + off.ib_loc) : 0;
  if (old_loc_va) {
    memcpy(ret, as_ptr(old_loc_va), off.loc_size);
  } else {
    memset(ret, 0, off.loc_size);
  }
  if (self_va && loc) {
    const u64 new_loc_va = env.alloc(env.user, off.loc_size);
    if (new_loc_va) {
      memcpy(as_ptr(new_loc_va), loc, off.loc_size);
      env.write_ptr(env.user, self_va + off.ib_loc, new_loc_va);
      const u64 sb_va = env.read_ptr(env.user, self_va + off.bios_strbuf);
      if (sb_va) trt_msvcp140_streambuf_imbue(&env, sb_va, new_loc_va);
    }
  }
  return ret;
}

// _Locinfo ctor/dtor (MSVCP140 locale). _Locinfo's first member is the
// locale-name _Yarn<char> (offset 0, 16 bytes); the ctor stores the name
// in it, the dtor frees the yarn's copy. The remaining _Locinfo fields
// are locale-category handles the "C" facets never read, so they are left
// as the guest allocated them. The ctor zeroes the yarn first: the guest
// allocates the _Locinfo (often on its stack) and the yarn may hold
// garbage, which yarn_assign_cstr would otherwise try to free.
static void* TRT_GUEST_ABI msvcp_locinfo_ctor(void* self, const char* name) {
  if (!self) return nullptr;
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  const u64 self_va = as_va(self);
  env.write_ptr(env.user, self_va, 0);
  trt_msvcp120_yarn_assign_cstr(&env, self_va, as_va(name));
  return self;
}
static void TRT_GUEST_ABI msvcp_locinfo_dtor(void* self) {
  if (!self) return;
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  const u64 self_va = as_va(self);
  const u64 str_va = env.read_ptr(env.user, self_va);
  if (str_va) {
    env.free_mem(env.user, str_va);
    env.write_ptr(env.user, self_va, 0);
  }
}
static void TRT_GUEST_ABI msvcp120_codecvt_wchar_dtor(void* self) {
  // codecvt<wchar_t>::~codecvt(): the facet holds no heap state (the _Cvtvec
  // is inline storage written by the ctor) and the base facet dtor is a
  // no-op, so destroying in place is a no-op. (The deleting dtor goes through
  // the vtable slot 0 / pe64_vcall_facet_dtor, not this import.)
  (void)self;
}
static void* TRT_GUEST_ABI msvcp120_basic_ostream_print_ulonglong(void* self, u64 val) {
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  return as_ptr(trt_msvcp120_basic_ostream_print_ulonglong(&env, as_va(self), val));
}


// ---- ctype<char> facet (MSVCP140, run54 OSRS) --------------------------
// MSVC ctype_base::mask bits (xlocale). The "C" locale classification comes
// straight from the host <ctype.h>, which is the C locale.
static const i32 kCtypeSpace = 0x0001;
static const i32 kCtypePrint = 0x0002;
static const i32 kCtypeCntrl = 0x0004;
static const i32 kCtypeUpper = 0x0008;
static const i32 kCtypeLower = 0x0010;
static const i32 kCtypeDigit = 0x0020;
static const i32 kCtypePunct = 0x0040;
static const i32 kCtypeXdigit = 0x0080;
static const i32 kCtypeAlpha = 0x0100;
static const i32 kCtypeAlnum = 0x0200;
static const i32 kCtypeGraph = 0x0400;

static i32 ctype_char_mask(unsigned char ch) {
  i32 m = 0;
  if (isspace(ch)) m |= kCtypeSpace;
  if (isprint(ch)) m |= kCtypePrint;
  if (iscntrl(ch)) m |= kCtypeCntrl;
  if (isupper(ch)) m |= kCtypeUpper;
  if (islower(ch)) m |= kCtypeLower;
  if (isdigit(ch)) m |= kCtypeDigit;
  if (ispunct(ch)) m |= kCtypePunct;
  if (isxdigit(ch)) m |= kCtypeXdigit;
  if (isalpha(ch)) m |= kCtypeAlpha;
  if (isalnum(ch)) m |= kCtypeAlnum;
  if (isgraph(ch)) m |= kCtypeGraph;
  return m;
}

// ctype<char> virtuals, in MSVC vtable order (slots 3-14 after the facet
// base slots 0-2: vector dtor, _Incref, _Decref).
static u8 TRT_GUEST_ABI msvcp_ctype_do_is(const void*, i32 mask, char ch) {
  return (ctype_char_mask((unsigned char)ch) & mask) != 0 ? 1 : 0;
}
static const char* TRT_GUEST_ABI msvcp_ctype_do_is_range(const void*, const char* first,
                                                          const char* last, i32* vec) {
  if (!first || !last || !vec) return last;
  for (const char* p = first; p < last; ++p)
    vec[p - first] = ctype_char_mask((unsigned char)*p);
  return last;
}
static const char* TRT_GUEST_ABI msvcp_ctype_do_scan_is(const void*, i32 mask,
                                                         const char* first, const char* last) {
  if (!first || !last) return last;
  for (const char* p = first; p < last; ++p)
    if ((ctype_char_mask((unsigned char)*p) & mask) != 0) return p;
  return last;
}
static const char* TRT_GUEST_ABI msvcp_ctype_do_scan_not(const void*, i32 mask,
                                                          const char* first, const char* last) {
  if (!first || !last) return last;
  for (const char* p = first; p < last; ++p)
    if ((ctype_char_mask((unsigned char)*p) & mask) == 0) return p;
  return last;
}
static char TRT_GUEST_ABI msvcp_ctype_do_toupper(const void*, char ch) {
  return (char)toupper((unsigned char)ch);
}
static const char* TRT_GUEST_ABI msvcp_ctype_do_toupper_range(const void*, char* first,
                                                               const char* last) {
  if (!first || !last) return last;
  for (char* p = first; p < last; ++p) *p = (char)toupper((unsigned char)*p);
  return last;
}
static char TRT_GUEST_ABI msvcp_ctype_do_tolower(const void*, char ch) {
  return (char)tolower((unsigned char)ch);
}
static const char* TRT_GUEST_ABI msvcp_ctype_do_tolower_range(const void*, char* first,
                                                               const char* last) {
  if (!first || !last) return last;
  for (char* p = first; p < last; ++p) *p = (char)tolower((unsigned char)*p);
  return last;
}
static char TRT_GUEST_ABI msvcp_ctype_do_widen(const void*, char ch) { return ch; }
static const char* TRT_GUEST_ABI msvcp_ctype_do_widen_range(const void*, const char* first,
                                                             const char* last, char* dest) {
  if (!first || !last || !dest) return last;
  for (const char* p = first; p < last; ++p) dest[p - first] = *p;
  return last;
}
static char TRT_GUEST_ABI msvcp_ctype_do_narrow(const void*, char ch, char) { return ch; }
static const char* TRT_GUEST_ABI msvcp_ctype_do_narrow_range(const void*, const char* first,
                                                              const char* last, char, char* dest) {
  if (!first || !last || !dest) return last;
  for (const char* p = first; p < last; ++p) dest[p - first] = *p;
  return last;
}

// ctype<char> vtable: 15 slots (3 facet base + 12 ctype virtuals).
const void* const g_pe64_vtable_ctype_char[15] = {
    reinterpret_cast<const void*>(&msvcp120_locale_facet_vector_dtor),
    reinterpret_cast<const void*>(&msvcp120_locale_facet_incref),
    reinterpret_cast<const void*>(&msvcp120_locale_facet_decref),
    reinterpret_cast<const void*>(&msvcp_ctype_do_is),
    reinterpret_cast<const void*>(&msvcp_ctype_do_is_range),
    reinterpret_cast<const void*>(&msvcp_ctype_do_scan_is),
    reinterpret_cast<const void*>(&msvcp_ctype_do_scan_not),
    reinterpret_cast<const void*>(&msvcp_ctype_do_toupper),
    reinterpret_cast<const void*>(&msvcp_ctype_do_toupper_range),
    reinterpret_cast<const void*>(&msvcp_ctype_do_tolower),
    reinterpret_cast<const void*>(&msvcp_ctype_do_tolower_range),
    reinterpret_cast<const void*>(&msvcp_ctype_do_widen),
    reinterpret_cast<const void*>(&msvcp_ctype_do_widen_range),
    reinterpret_cast<const void*>(&msvcp_ctype_do_narrow),
    reinterpret_cast<const void*>(&msvcp_ctype_do_narrow_range),
};

// ctype<char>::_Getcat: create the facet once (16-byte bare facet over the
// ctype vtable), return the ctype category (2).
static u64 TRT_GUEST_ABI msvcp_ctype_char_getcat(void** pfacet, const void* loc) {
  (void)loc;
  if (pfacet && *pfacet == nullptr) {
    const trt_msvcp140_env env = make_pe64_msvcp_env();
    const msvcp140_abi_offsets off = get_abi_offsets(true);
    const u64 obj_va = env.alloc(env.user, off.facet_size);
    if (obj_va) {
      env.write_ptr(env.user, obj_va, (u64)g_pe64_vtable_ctype_char);
      env.write_i32(env.user, obj_va + off.facet_refs, 0);
      *pfacet = as_ptr(obj_va);
    }
  }
  return 2;
}


// ---- time_get<char> facet (MSVCP140, run54 OSRS) ------------------------
// MSVC struct tm layout (9 ints, 36 bytes).
static const u64 kTmSec = 0, kTmMin = 4, kTmHour = 8, kTmMday = 12, kTmMon = 16;
static const u64 kTmYear = 20, kTmWday = 24;

// istreambuf_iterator<char> (MSVC x64, 16 bytes): streambuf* at 0, then a
// cached char and a _Got flag. The return iterator is built by copying the
// input iterator and clearing bytes 8-9 (cached char + _Got), so the next
// dereference re-reads from the streambuf at its advanced position.
static const u64 kIterSize = 16;

static const char* const kMonthAbbrev[12] = {
    "Jan", "Feb", "Mar", "Apr", "May", "Jun",
    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
static const char* const kMonthFull[12] = {
    "January", "February", "March", "April", "May", "June",
    "July", "August", "September", "October", "November", "December"};
static const char* const kWeekdayAbbrev[7] = {
    "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
static const char* const kWeekdayFull[7] = {
    "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};

// Read up to max_digits decimal digits from the streambuf into *val.
// Returns the number of digits consumed (0 = none). Advances the get area.
static int tg_read_uint(const trt_msvcp140_env* env, const msvcp140_abi_offsets& off,
                        u64 sb_va, int max_digits, int* val) {
  int v = 0, n = 0;
  while (n < max_digits) {
    const i32 ch = sb_sgetc_inline(env, off, sb_va);
    if (ch < '0' || ch > '9') break;
    v = v * 10 + (ch - '0');
    ++n;
    sb_snextc_inline(env, off, sb_va);
  }
  if (val) *val = v;
  return n;
}

// Consume the exact separator char if present; return true when consumed.
static bool tg_expect(const trt_msvcp140_env* env, const msvcp140_abi_offsets& off,
                      u64 sb_va, char want) {
  if (sb_sgetc_inline(env, off, sb_va) != (i32)(unsigned char)want) return false;
  sb_snextc_inline(env, off, sb_va);
  return true;
}

// Match a month/weekday name (abbrev or full, case-insensitive) at the
// streambuf position; on a match consume it and return the index, else -1.
static int tg_match_name(const trt_msvcp140_env* env, const msvcp140_abi_offsets& off,
                         u64 sb_va, const char* const* names, int count, bool full) {
  char buf[16];
  int n = 0;
  while (n < 15) {
    const i32 ch = sb_sgetc_inline(env, off, sb_va);
    if ((ch < 'A' || ch > 'Z') && (ch < 'a' || ch > 'z')) break;
    buf[n++] = (char)ch;
    sb_snextc_inline(env, off, sb_va);
  }
  buf[n] = '\0';
  if (n == 0) return -1;
  for (int i = 0; i < count; ++i) {
    const char* cand = names[i];
    // Compare case-insensitively; accept the abbrev (3 chars) or the full name.
    int j = 0;
    while (buf[j] && cand[j] &&
           tolower((unsigned char)buf[j]) == tolower((unsigned char)cand[j])) ++j;
    if (buf[j] == '\0' && (j == 3 || (full && cand[j] == '\0'))) return i;
  }
  return -1;
}

// Parse a date into the tm: MM/DD/YYYY, MM/DD/YY (C locale, mdy), or
// YYYY-MM-DD (ISO, accepted as a fallback). Returns false on failure.
static bool tg_parse_date(const trt_msvcp140_env* env, const msvcp140_abi_offsets& off,
                          u64 sb_va, u64 tm_va) {
  int a = 0, b = 0, c = 0;
  if (tg_read_uint(env, off, sb_va, 4, &a) == 0) return false;
  // ISO form: YYYY-MM-DD (first field is 4 digits followed by '-').
  if (sb_sgetc_inline(env, off, sb_va) == '-') {
    if (a < 1000 || a > 9999) return false;
    sb_snextc_inline(env, off, sb_va);
    if (tg_read_uint(env, off, sb_va, 2, &b) == 0 || b < 1 || b > 12) return false;
    if (!tg_expect(env, off, sb_va, '-')) return false;
    if (tg_read_uint(env, off, sb_va, 2, &c) == 0 || c < 1 || c > 31) return false;
    env->write_i32(env->user, tm_va + kTmYear, a - 1900);
    env->write_i32(env->user, tm_va + kTmMon, b - 1);
    env->write_i32(env->user, tm_va + kTmMday, c);
    return true;
  }
  // C locale form: MM/DD/YYYY or MM/DD/YY.
  if (!tg_expect(env, off, sb_va, '/')) return false;
  if (tg_read_uint(env, off, sb_va, 2, &b) == 0 || b < 1 || b > 31) return false;
  if (!tg_expect(env, off, sb_va, '/')) return false;
  const int nd = tg_read_uint(env, off, sb_va, 4, &c);
  if (nd == 0) return false;
  if (a < 1 || a > 12) return false;
  if (nd <= 2) c += (c < 70) ? 2000 : 1900;  // 2-digit year: 00-69 -> 2000s
  env->write_i32(env->user, tm_va + kTmMon, a - 1);
  env->write_i32(env->user, tm_va + kTmMday, b);
  env->write_i32(env->user, tm_va + kTmYear, c - 1900);
  return true;
}

// Parse a time into the tm: HH:MM:SS (24h) or HH:MM:SS AM/PM. Seconds are
// optional. Returns false on failure.
static bool tg_parse_time(const trt_msvcp140_env* env, const msvcp140_abi_offsets& off,
                          u64 sb_va, u64 tm_va) {
  int h = 0, m = 0, s = 0;
  if (tg_read_uint(env, off, sb_va, 2, &h) == 0 || h > 23) return false;
  if (!tg_expect(env, off, sb_va, ':')) return false;
  if (tg_read_uint(env, off, sb_va, 2, &m) == 0 || m > 59) return false;
  if (tg_expect(env, off, sb_va, ':')) {
    if (tg_read_uint(env, off, sb_va, 2, &s) == 0 || s > 60) return false;
  }
  // Optional AM/PM (consume a space first if present).
  if (sb_sgetc_inline(env, off, sb_va) == ' ') sb_snextc_inline(env, off, sb_va);
  const i32 c0 = sb_sgetc_inline(env, off, sb_va);
  if (c0 == 'A' || c0 == 'a' || c0 == 'P' || c0 == 'p') {
    sb_snextc_inline(env, off, sb_va);
    const i32 c1 = sb_sgetc_inline(env, off, sb_va);
    if (c1 == 'M' || c1 == 'm') sb_snextc_inline(env, off, sb_va);
    const bool pm = (c0 == 'P' || c0 == 'p');
    if (h == 12) h = pm ? 12 : 0;
    else if (pm) h += 12;
  }
  env->write_i32(env->user, tm_va + kTmHour, h);
  env->write_i32(env->user, tm_va + kTmMin, m);
  env->write_i32(env->user, tm_va + kTmSec, s);
  return true;
}

// Core do_get worker: parse per the fmt char, fill the tm, set *state_out
// (failbit on failure, eofbit when the stream ends). Returns false on failure.
static bool tg_do_get_impl(const trt_msvcp140_env* env, const msvcp140_abi_offsets& off,
                           u64 sb_va, u64 tm_va, char fmt, i32* state_out) {
  if (!sb_va || !tm_va) { if (state_out) *state_out |= kIoFailbit; return false; }
  bool ok = false;
  switch (fmt) {
    case 'x': ok = tg_parse_date(env, off, sb_va, tm_va); break;
    case 'X': ok = tg_parse_time(env, off, sb_va, tm_va); break;
    case 'Y': { int y = 0; ok = tg_read_uint(env, off, sb_va, 4, &y) == 4 && y >= 1000;
                if (ok) env->write_i32(env->user, tm_va + kTmYear, y - 1900); break; }
    case 'y': { int y = 0; ok = tg_read_uint(env, off, sb_va, 2, &y) == 2;
                if (ok) env->write_i32(env->user, tm_va + kTmYear, y + ((y < 70) ? 100 : 0)); break; }
    case 'm': { int v = 0; ok = tg_read_uint(env, off, sb_va, 2, &v) >= 1 && v >= 1 && v <= 12;
                if (ok) env->write_i32(env->user, tm_va + kTmMon, v - 1); break; }
    case 'd': case 'e': { int v = 0; ok = tg_read_uint(env, off, sb_va, 2, &v) >= 1 && v >= 1 && v <= 31;
                if (ok) env->write_i32(env->user, tm_va + kTmMday, v); break; }
    case 'H': { int v = 0; ok = tg_read_uint(env, off, sb_va, 2, &v) >= 1 && v <= 23;
                if (ok) env->write_i32(env->user, tm_va + kTmHour, v); break; }
    case 'I': { int v = 0; ok = tg_read_uint(env, off, sb_va, 2, &v) >= 1 && v >= 1 && v <= 12;
                if (ok) env->write_i32(env->user, tm_va + kTmHour, v % 12); break; }
    case 'M': { int v = 0; ok = tg_read_uint(env, off, sb_va, 2, &v) >= 1 && v <= 59;
                if (ok) env->write_i32(env->user, tm_va + kTmMin, v); break; }
    case 'S': { int v = 0; ok = tg_read_uint(env, off, sb_va, 2, &v) >= 1 && v <= 60;
                if (ok) env->write_i32(env->user, tm_va + kTmSec, v); break; }
    case 'b': case 'B': { const int idx = tg_match_name(env, off, sb_va, fmt == 'B' ? kMonthFull : kMonthAbbrev, 12, fmt == 'B');
                ok = idx >= 0; if (ok) env->write_i32(env->user, tm_va + kTmMon, idx); break; }
    case 'a': case 'A': { const int idx = tg_match_name(env, off, sb_va, fmt == 'A' ? kWeekdayFull : kWeekdayAbbrev, 7, fmt == 'A');
                ok = idx >= 0; if (ok) env->write_i32(env->user, tm_va + kTmWday, idx); break; }
    case 'p': { const i32 c0 = sb_sgetc_inline(env, off, sb_va);
                if (c0 == 'A' || c0 == 'a' || c0 == 'P' || c0 == 'p') {
                  sb_snextc_inline(env, off, sb_va);
                  const i32 c1 = sb_sgetc_inline(env, off, sb_va);
                  if (c1 == 'M' || c1 == 'm') sb_snextc_inline(env, off, sb_va);
                  const int h = env->read_i32(env->user, tm_va + kTmHour);
                  if ((c0 == 'P' || c0 == 'p') && h < 12) env->write_i32(env->user, tm_va + kTmHour, h + 12);
                  if ((c0 == 'A' || c0 == 'a') && h == 12) env->write_i32(env->user, tm_va + kTmHour, 0);
                  ok = true;
                } break; }
    default: break;
  }
  if (!ok && state_out) *state_out |= kIoFailbit;
  if (sb_sgetc_inline(env, off, sb_va) == -1 && state_out) *state_out |= kIoEofbit;
  return ok;
}

// time_get<char> virtuals, in MSVC vtable order (slots 3-7 after the facet
// base slots 0-2). Iterators are 16-byte structs passed by invisible
// reference; the return iterator comes back through the hidden ret pointer.
static i32 TRT_GUEST_ABI msvcp_time_get_do_date_order(const void*) {
  return 2;  // mdy (month/day/year) for the C locale
}
static void* TRT_GUEST_ABI msvcp_time_get_do_get_weekday(const void*, void* ret,
    const void* first, const void*, void*, i32* state, void* tm_ptr) {
  if (!ret) return nullptr;
  if (first) memcpy(ret, first, (size_t)kIterSize);
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  const u64 sb_va = first ? env.read_ptr(env.user, as_va(first)) : 0;
  i32 st = 0;
  const int idx = sb_va ? tg_match_name(&env, off, sb_va, kWeekdayAbbrev, 7, false) : -1;
  if (idx >= 0 && tm_ptr) env.write_i32(env.user, as_va(tm_ptr) + kTmWday, idx);
  else st |= kIoFailbit;
  if (sb_va && sb_sgetc_inline(&env, off, sb_va) == -1) st |= kIoEofbit;
  if (state) *state |= st;
  if (ret) { memset((char*)ret + 8, 0, 2); }
  return ret;
}
static void* TRT_GUEST_ABI msvcp_time_get_do_get_monthname(const void*, void* ret,
    const void* first, const void*, void*, i32* state, void* tm_ptr) {
  if (!ret) return nullptr;
  if (first) memcpy(ret, first, (size_t)kIterSize);
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  const u64 sb_va = first ? env.read_ptr(env.user, as_va(first)) : 0;
  i32 st = 0;
  const int idx = sb_va ? tg_match_name(&env, off, sb_va, kMonthAbbrev, 12, false) : -1;
  if (idx >= 0 && tm_ptr) env.write_i32(env.user, as_va(tm_ptr) + kTmMon, idx);
  else st |= kIoFailbit;
  if (sb_va && sb_sgetc_inline(&env, off, sb_va) == -1) st |= kIoEofbit;
  if (state) *state |= st;
  if (ret) { memset((char*)ret + 8, 0, 2); }
  return ret;
}
static void* TRT_GUEST_ABI msvcp_time_get_do_get_year(const void*, void* ret,
    const void* first, const void*, void*, i32* state, void* tm_ptr) {
  if (!ret) return nullptr;
  if (first) memcpy(ret, first, (size_t)kIterSize);
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  const u64 sb_va = first ? env.read_ptr(env.user, as_va(first)) : 0;
  i32 st = 0;
  int y = 0;
  const int nd = sb_va ? tg_read_uint(&env, off, sb_va, 4, &y) : 0;
  if (nd == 4 && y >= 1000 && tm_ptr) env.write_i32(env.user, as_va(tm_ptr) + kTmYear, y - 1900);
  else if (nd == 2 && tm_ptr) env.write_i32(env.user, as_va(tm_ptr) + kTmYear, y + ((y < 70) ? 100 : 0));
  else st |= kIoFailbit;
  if (sb_va && sb_sgetc_inline(&env, off, sb_va) == -1) st |= kIoEofbit;
  if (state) *state |= st;
  if (ret) { memset((char*)ret + 8, 0, 2); }
  return ret;
}
static void* TRT_GUEST_ABI msvcp_time_get_do_get(const void*, void* ret,
    const void* first, const void*, void*, i32* state, void* tm_ptr, char fmt) {
  if (!ret) return nullptr;
  if (first) memcpy(ret, first, (size_t)kIterSize);
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  const u64 sb_va = first ? env.read_ptr(env.user, as_va(first)) : 0;
  i32 st = 0;
  tg_do_get_impl(&env, off, sb_va, as_va(tm_ptr), fmt, &st);
  if (state) *state |= st;
  if (ret) { memset((char*)ret + 8, 0, 2); }
  return ret;
}

// time_get<char> vtable: 8 slots (3 facet base + 5 time_get virtuals).
const void* const g_pe64_vtable_time_get_char[8] = {
    reinterpret_cast<const void*>(&msvcp120_locale_facet_vector_dtor),
    reinterpret_cast<const void*>(&msvcp120_locale_facet_incref),
    reinterpret_cast<const void*>(&msvcp120_locale_facet_decref),
    reinterpret_cast<const void*>(&msvcp_time_get_do_date_order),
    reinterpret_cast<const void*>(&msvcp_time_get_do_get_weekday),
    reinterpret_cast<const void*>(&msvcp_time_get_do_get_monthname),
    reinterpret_cast<const void*>(&msvcp_time_get_do_get_year),
    reinterpret_cast<const void*>(&msvcp_time_get_do_get),
};

// time_get<char>::_Getcat: create the facet once (16-byte bare facet over
// the time_get vtable), return the time category (16).
static u64 TRT_GUEST_ABI msvcp_time_get_char_getcat(void** pfacet, const void* loc) {
  (void)loc;
  if (pfacet && *pfacet == nullptr) {
    const trt_msvcp140_env env = make_pe64_msvcp_env();
    const msvcp140_abi_offsets off = get_abi_offsets(true);
    const u64 obj_va = env.alloc(env.user, off.facet_size);
    if (obj_va) {
      env.write_ptr(env.user, obj_va, (u64)g_pe64_vtable_time_get_char);
      env.write_i32(env.user, obj_va + off.facet_refs, 0);
      *pfacet = as_ptr(obj_va);
    }
  }
  return 16;
}

// time_get<char>::id (DATA): the facet's static id object, like the
// time_put id above (g_pe64_msvcp140_time_put_char_id).
u64 g_pe64_msvcp140_time_get_char_id = 0;

// time_get<char>::get: the public (non-virtual) entry. Dispatches to the
// facet's do_get virtual (vtable slot 7) so a derived time_get is honoured;
// falls back to the local parser when the facet has no vtable.
static void* TRT_GUEST_ABI msvcp_time_get_get(void* self, void* ret,
    const void* first, const void* last, void* ios_base, i32* state, void* tm_ptr, char fmt) {
  (void)ios_base;
  if (!ret) return nullptr;
  if (first) memcpy(ret, first, (size_t)kIterSize);
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  const u64 sb_va = first ? env.read_ptr(env.user, as_va(first)) : 0;
  i32 st = 0;
  bool dispatched = false;
  if (self) {
    const u64 vptr = env.read_ptr(env.user, as_va(self));
    if (vptr) {
      const u64 fn = env.read_ptr(env.user, vptr + 7u * sizeof(void*));
      if (fn) {
        typedef void*(TRT_GUEST_ABI * pfn_do_get)(const void*, void*, const void*,
            const void*, void*, i32*, void*, char);
        reinterpret_cast<pfn_do_get>(static_cast<uintptr_t>(fn))(
            self, ret, first, last, ios_base, &st, tm_ptr, fmt);
        dispatched = true;
      }
    }
  }
  if (!dispatched) tg_do_get_impl(&env, off, sb_va, as_va(tm_ptr), fmt, &st);
  if (state) *state |= st;
  if (ret) { memset((char*)ret + 8, 0, 2); }
  return ret;
}

// Wine dlls/msvcp90/math.c (42c95e676ec8), with the numeric values from
// Wine's Windows CRT math.h. The host FP_* values differ.
static i16 msvcp_fp_class(int host_class) {
  switch (host_class) {
    case FP_NAN: return 2;
    case FP_INFINITE: return 1;
    case FP_ZERO: return 0;
    case FP_SUBNORMAL: return -2;
    default: return -1;
  }
}

extern "C" i16 TRT_GUEST_ABI trt_msvcp_dtest(const double* value) {
  return msvcp_fp_class(std::fpclassify(*value));
}
extern "C" i16 TRT_GUEST_ABI trt_msvcp_fdtest(const float* value) {
  return msvcp_fp_class(std::fpclassify(*value));
}
extern "C" double TRT_GUEST_ABI trt_msvcp_cosh(double value, double scale) {
  return scale * cosh(value);
}
extern "C" double TRT_GUEST_ABI trt_msvcp_sinh(double value, double scale) {
  return scale * sinh(value);
}
extern "C" float TRT_GUEST_ABI trt_msvcp_fcosh(float value, float scale) {
  return static_cast<float>(scale * cosh(static_cast<double>(value)));
}
extern "C" float TRT_GUEST_ABI trt_msvcp_fsinh(float value, float scale) {
  return static_cast<float>(scale * sinh(static_cast<double>(value)));
}

// PE64 MSVCP140_2 imports this out of line. Widen before taking a norm
// so a representable result does not disappear in intermediate squares.
static float TRT_GUEST_ABI msvcp_hypot3f(float x, float y, float z) {
  return (float)hypot(hypot((double)x, (double)y), (double)z);
}


// ---- Queued telemetry MSVCP140 / MSVCP140_1 gap fixes ----
// (NBA 2K20, Spider-Man Remastered, Metro 2033 Redux, OpenTTD, OSRS, ps3 emulator)
static void TRT_GUEST_ABI msvcp_ios_base_vdtor(void* /*self*/, u32 /*flags*/) {}
static void* g_pe64_vtable_ios_base[4] = {
    (void*)&msvcp_ios_base_vdtor,
    nullptr,
    nullptr,
    nullptr,
};
static void TRT_GUEST_ABI msvcp_ios_base_dtor_static(void* /*self*/) {}
// Virtual ios_base destructor (x64 ??1ios_base@std@@UEAA@XZ). The ios_base
// subobject sits at offset 0 of basic_ios, and the shared dtor frees the
// locale/array/callback members and nulls them, so a second call after
// basic_ios::~basic_ios is a harmless no-op.
static void* TRT_GUEST_ABI msvcp_ios_base_dtor(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  trt_msvcp140_basic_ios_dtor(&env, as_va(self));
  return self;
}
static u8 TRT_GUEST_ABI msvcp_ios_base_op_not(void* self) {
  return msvcp_ios_base_fail(self);
}
static i32 TRT_GUEST_ABI msvcp_basic_istream_peek(void* self) {
  if (!self) return -1;
  // basic_istream inherits basic_ios; try reading streambuf via existing sgetc path
  const trt_msvcp140_env env = make_pe64_msvcp120_env();
  // Safely check rdbuf pointer at basic_ios offset +0x48 (standard MSVC x64 layout)
  void* sb = nullptr;
  memcpy(&sb, (const u8*)self + 0x48, sizeof(sb));
  if (!sb) return -1;
  (void)env;
  return msvcp_sb_sgetc(sb);
}
static void TRT_GUEST_ABI msvcp_exception_ptr_current(void* out_ep) {
  if (out_ep) memset(out_ep, 0, 16);
}
static void TRT_GUEST_ABI msvcp_xruntime_error(const char* msg) {
  msvcp_xout_of_range(msg ? msg : "runtime_error");
}
static void TRT_GUEST_ABI msvcp_throw_future_error(const void* /*ec*/) {
  msvcp_xout_of_range("future_error");
}
static void TRT_GUEST_ABI msvcp_rethrow_future_exception(void* /*ep*/) {
  msvcp_xout_of_range("future_exception");
}
static void* TRT_GUEST_ABI msvcp__Fiopen_w(const u16* path, i32 mode, i32 prot) {
  if (!path) return nullptr;
  char narrow[1024];
  size_t i = 0;
  for (; path[i] && i + 1 < sizeof(narrow); ++i) {
    narrow[i] = (path[i] < 0x80) ? (char)path[i] : '?';
  }
  narrow[i] = 0;
  return msvcp__Fiopen(narrow, mode, prot);
}
static void* TRT_GUEST_ABI msvcp_locinfo_ctor_cat(void* self, i32 /*cat*/, const char* name) {
  if (self) {
    memset(self, 0, 64);
    const char* n = (name && name[0]) ? name : "C";
    // Store name pointer at offset 8 if caller queries _Getname
    memcpy((u8*)self + 8, &n, sizeof(n));
  }
  return self;
}
static const char* TRT_GUEST_ABI msvcp_locinfo_getname(const void* /*self*/) {
  return "C";
}
static const u16* TRT_GUEST_ABI msvcp_locinfo_w_getmonths(const void* /*self*/) {
  static const u16 k_months[] = {
      ':','J','a','n',':','J','a','n','u','a','r','y',
      ':','F','e','b',':','F','e','b','r','u','a','r','y',
      ':','M','a','r',':','M','a','r','c','h',
      ':','A','p','r',':','A','p','r','i','l',
      ':','M','a','y',':','M','a','y',
      ':','J','u','n',':','J','u','n','e',
      ':','J','u','l',':','J','u','l','y',
      ':','A','u','g',':','A','u','g','u','s','t',
      ':','S','e','p',':','S','e','p','t','e','m','b','e','r',
      ':','O','c','t',':','O','c','t','o','b','e','r',
      ':','N','o','v',':','N','o','v','e','m','b','e','r',
      ':','D','e','c',':','D','e','c','e','m','b','e','r', 0};
  return k_months;
}
static const u16* TRT_GUEST_ABI msvcp_locinfo_w_getdays(const void* /*self*/) {
  static const u16 k_days[] = {
      ':','S','u','n',':','S','u','n','d','a','y',
      ':','M','o','n',':','M','o','n','d','a','y',
      ':','T','u','e',':','T','u','e','s','d','a','y',
      ':','W','e','d',':','W','e','d','n','e','s','d','a','y',
      ':','T','h','u',':','T','h','u','r','s','d','a','y',
      ':','F','r','i',':','F','r','i','d','a','y',
      ':','S','a','t',':','S','a','t','u','r','d','a','y', 0};
  return k_days;
}
static void* TRT_GUEST_ABI msvcp_locinfo_getcvt(const void* /*self*/, void* out_cvt) {
  if (out_cvt) {
    memset(out_cvt, 0, 44);
    u32 max_ch = 1;
    memcpy((u8*)out_cvt + 4, &max_ch, 4);  // _Mbcurmax = 1 (C locale)
  }
  return out_cvt;
}
static i32 TRT_GUEST_ABI msvcp__Mbrtowc(u16* pwc, const char* s, size_t n,
                                        void* /*pst*/, const void* /*pcvt*/) {
  if (!s || n == 0) return 0;
  if (*s == '\0') {
    if (pwc) *pwc = 0;
    return 0;
  }
  if (pwc) *pwc = (u16)(u8)*s;
  return 1;
}
static void* TRT_GUEST_ABI msvcp_locimp_new_bool(u8 /*transparent*/) {
  return msvcp_locale_init(0);
}
static void* TRT_GUEST_ABI msvcp_locimp_makeloc(const void* /*lobj*/, i32 /*cat*/,
                                                void* ptr, const void* /*loc*/) {
  return ptr ? ptr : msvcp_locale_init(0);
}

// Facet IDs + minimal real implementations for time_get<char>, time_put<char>, ctype<wchar_t>
static u64 g_pe64_msvcp140_ctype_wchar_id = 32;
static u64 g_pe64_msvcp140_numpunct_char_id = 33;
static u64 g_pe64_msvcp140_time_get_facet_obj[4] = {};
static u64 g_pe64_msvcp140_time_put_facet_obj[4] = {};
static u64 g_pe64_msvcp140_ctype_wchar_facet_obj[4] = {};

static u64 TRT_GUEST_ABI msvcp_time_get_getcat(void** out_facet, const void* /*loc*/) {
  if (out_facet) *out_facet = (void*)g_pe64_msvcp140_time_get_facet_obj;
  return 16;  // LC_TIME
}
static u64 TRT_GUEST_ABI msvcp_time_put_getcat(void** out_facet, const void* /*loc*/) {
  if (out_facet) *out_facet = (void*)g_pe64_msvcp140_time_put_facet_obj;
  return 16;  // LC_TIME
}
static void* TRT_GUEST_ABI msvcp_time_get_get_mod(const void* /*self*/, void* out_iter,
                                              void* first, void* /*last*/, void* /*ios*/,
                                              i32* state, void* /*tm*/, char /*fmt*/, char /*mod*/) {
  if (state) *state |= 2;  // failbit (honest: not parsed)
  if (out_iter && first) memcpy(out_iter, first, 16);
  return out_iter;
}
static void* TRT_GUEST_ABI msvcp_time_put_put(const void* /*self*/, void* out_iter,
                                              void* dest, void* /*ios*/, char /*fill*/,
                                              const void* /*tm*/, char /*fmt*/, char /*mod*/) {
  if (out_iter && dest) memcpy(out_iter, dest, 16);
  return out_iter;
}
static u64 TRT_GUEST_ABI msvcp_ctype_wchar_getcat(void** out_facet, const void* /*loc*/) {
  if (out_facet) *out_facet = (void*)g_pe64_msvcp140_ctype_wchar_facet_obj;
  return 2;  // LC_CTYPE
}
static u16 TRT_GUEST_ABI msvcp_ctype_wchar_widen(const void* /*self*/, char ch) {
  return (u16)(u8)ch;
}

// Wide streambuf / ostream helpers (2-byte elements via shared streambuf core)
static void* TRT_GUEST_ABI msvcp_sb_w_ctor(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_streambuf_ctor(&env, as_va(self)));
}
static void TRT_GUEST_ABI msvcp_sb_w_dtor(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  trt_msvcp140_streambuf_dtor(&env, as_va(self));
}
static u16 TRT_GUEST_ABI msvcp_sb_w_sputc(void* self, u16 ch) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return (u16)trt_msvcp140_streambuf_sputc_w(&env, as_va(self), ch);
}
static u16* TRT_GUEST_ABI msvcp_sb_w_pninc(void* self) {
  if (!self) return nullptr;
  const msvcp140_abi_offsets off = get_abi_offsets(true);
  const u64 va = as_va(self);
  const u64 pwpos = pe64_read_ptr(nullptr, va + off.sb_pwpos);
  const u64 pwsize = pe64_read_ptr(nullptr, va + off.sb_pwsize);
  if (!pwpos || !pwsize) return nullptr;
  const i32 cnt = pe64_read_i32(nullptr, pwsize);
  if (cnt <= 0) return nullptr;
  const u64 cur = pe64_read_ptr(nullptr, pwpos);
  if (!cur) return nullptr;
  pe64_write_ptr(nullptr, pwpos, cur + 2);
  pe64_write_i32(nullptr, pwsize, cnt - 1);
  return (u16*)as_ptr(cur);
}
static void TRT_GUEST_ABI msvcp_sb_w_imbue(void* self, const void* loc) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  trt_msvcp140_streambuf_imbue(&env, as_va(self), as_va(loc));
}
static void* TRT_GUEST_ABI msvcp_sb_w_setbuf(void* self, u16* buf, i64 count) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_streambuf_setbuf(&env, as_va(self), as_va(buf), count));
}
static i64 TRT_GUEST_ABI msvcp_sb_w_showmanyc(void* /*self*/) { return 0; }
static i32 TRT_GUEST_ABI msvcp_sb_w_sync(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_streambuf_sync(&env, as_va(self));
}
static u16 TRT_GUEST_ABI msvcp_sb_w_uflow(void* self) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return (u16)trt_msvcp140_streambuf_uflow_w(&env, as_va(self));
}
static i64 TRT_GUEST_ABI msvcp_sb_w_xsgetn(void* self, u16* dst, i64 count) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_streambuf_xsgetn_w(&env, as_va(self), as_va(dst), count);
}
static i64 TRT_GUEST_ABI msvcp_sb_w_xsputn(void* self, const u16* src, i64 count) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_streambuf_xsputn_w(&env, as_va(self), as_va(src), count);
}
static i64 TRT_GUEST_ABI msvcp_sb_w_sputn(void* self, const u16* src, i64 count) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return trt_msvcp140_streambuf_sputn_w(&env, as_va(self), as_va(src), count);
}
static void* TRT_GUEST_ABI msvcp_basic_ostream_w_print_ulonglong(void* self, u64 val) {
  const trt_msvcp140_env env = make_pe64_msvcp_env();
  return as_ptr(trt_msvcp140_basic_ostream_w_print_ulonglong(&env, as_va(self), val));
}
static void* TRT_GUEST_ABI msvcp_basic_ostream_w_print_float(void* self, float /*v*/) { return self; }
static void* TRT_GUEST_ABI msvcp_basic_ostream_seekp_fpos(void* self, const void* /*fpos*/) { return self; }

// msvcp140_1.dll: std::pmr::memory_resource default aligned resource (ps3 emulator)
static void TRT_GUEST_ABI pmr_dtor(void* /*self*/, u32 /*flags*/) {}
static void* TRT_GUEST_ABI pmr_do_allocate(void* /*self*/, size_t bytes, size_t align) {
  if (bytes == 0) bytes = 1;
  if (align < sizeof(void*)) align = sizeof(void*);
  void* p = nullptr;
#if defined(_WIN32)
  p = _aligned_malloc(bytes, align);
#else
  if (posix_memalign(&p, align, bytes) != 0) p = nullptr;
#endif
  return p;
}
static void TRT_GUEST_ABI pmr_do_deallocate(void* /*self*/, void* p, size_t /*bytes*/, size_t /*align*/) {
  if (!p) return;
#if defined(_WIN32)
  _aligned_free(p);
#else
  free(p);
#endif
}
static u8 TRT_GUEST_ABI pmr_do_is_equal(const void* self, const void* other) {
  return self == other ? 1 : 0;
}
static void* g_pmr_default_vtable[4] = {
    (void*)&pmr_dtor,
    (void*)&pmr_do_allocate,
    (void*)&pmr_do_deallocate,
    (void*)&pmr_do_is_equal,
};
static void* g_pmr_default_obj = (void*)g_pmr_default_vtable;
static void* TRT_GUEST_ABI msvcp140_1_aligned_get_default_resource(void) {
  return (void*)&g_pmr_default_obj;
}

extern "C" int trt_bridge_register_msvcp140_fallback(void) {
  static const trt_named_fn k_msvcp140_fns[] = {
      {"_Dtest", (void*)&trt_msvcp_dtest},
      {"_FDtest", (void*)&trt_msvcp_fdtest},
      {"_LDtest", (void*)&trt_msvcp_dtest},
      {"_Cosh", (void*)&trt_msvcp_cosh},
      {"_FCosh", (void*)&trt_msvcp_fcosh},
      {"_LCosh", (void*)&trt_msvcp_cosh},
      {"_Sinh", (void*)&trt_msvcp_sinh},
      {"_FSinh", (void*)&trt_msvcp_fsinh},
      {"_LSinh", (void*)&trt_msvcp_sinh},
      // Upgraded iostream + _Cnd_* entries (_Fiopen, _Xbad_function_call kept)
      {"??0?$basic_ios@DU?$char_traits@D@std@@@std@@IEAA@XZ", (void*)&msvcp_basic_ios_ctor},
      {"??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@std@@@Z", (void*)&msvcp_basic_iostream_ctor},
      {"??0?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@std@@@Z", (void*)&msvcp_basic_istream_ctor_simple},
      {"??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@std@@@Z", (void*)&msvcp_basic_ostream_ctor_simple},
      {"??1?$basic_ios@DU?$char_traits@D@std@@@std@@UEAA@XZ", (void*)&msvcp_basic_ios_dtor},
      {"??1?$basic_iostream@DU?$char_traits@D@std@@@std@@UEAA@XZ", (void*)&msvcp_stream_dtor},
      {"??1?$basic_istream@DU?$char_traits@D@std@@@std@@UEAA@XZ", (void*)&msvcp_stream_dtor},
      {"??1?$basic_ostream@DU?$char_traits@D@std@@@std@@UEAA@XZ", (void*)&msvcp_stream_dtor},
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@M@Z", (void*)&msvcp_basic_ostream_print_float},
      {"?_Fiopen@std@@YAPEAU_iobuf@@PEBDHH@Z", (void*)&msvcp__Fiopen},
      {"?_Gnavail@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBA_JXZ", (void*)&msvcp_sb_gnavail},
      {"?_Gndec@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAPEADXZ", (void*)&msvcp_sb_gndec},
      {"?_Gninc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAPEADXZ", (void*)&msvcp_sb_gninc},
      {"?_Init@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXXZ", (void*)&msvcp_sb_init_empty},
      // Geometry Dash (run 63): _Init(char**,char**,int*,char**,char**,int*)
      // + basic_istream::_Ipfx (x64 form; the msvcp120 table had them only).
      {"?_Init@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXPEAPEAD0PEAH001@Z", (void*)&msvcp_sb_init},
      {"?_Ipfx@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA_N_N@Z", (void*)&msvcp120_basic_istream_ipfx},
      {"?_Lock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UEAAXXZ", (void*)&msvcp_sb_lock},
      {"?_Osfx@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAXXZ", (void*)&msvcp_basic_ostream_osfx},
      {"?_Pnavail@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBA_JXZ", (void*)&msvcp_sb_pnavail},
      {"?_Pninc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAPEADXZ", (void*)&msvcp_sb_pninc},
      {"?_Unlock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UEAAXXZ", (void*)&msvcp_sb_unlock},
      {"?_Xbad_function_call@std@@YAXXZ", (void*)&msvcp__Xbad_function_call},
      {"?eback@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBAPEADXZ", (void*)&msvcp_sb_eback},
      {"?egptr@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBAPEADXZ", (void*)&msvcp_sb_egptr},
      {"?epptr@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBAPEADXZ", (void*)&msvcp_sb_epptr},
      {"?fill@?$basic_ios@DU?$char_traits@D@std@@@std@@QEBADXZ", (void*)&msvcp_basic_ios_fill},
      {"?flush@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@XZ", (void*)&msvcp_basic_ostream_flush},
      {"?gbump@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXH@Z", (void*)&msvcp_sb_gbump},
      {"?getloc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEBA?AVlocale@2@XZ", (void*)&msvcp_sb_getloc},
      {"?gptr@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBAPEADXZ", (void*)&msvcp_sb_gptr},
      {"?pbase@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBAPEADXZ", (void*)&msvcp_sb_pbase},
      {"?pbump@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXH@Z", (void*)&msvcp_sb_pbump},
      {"?pptr@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEBAPEADXZ", (void*)&msvcp_sb_pptr},
      {"?rdbuf@?$basic_ios@DU?$char_traits@D@std@@@std@@QEBAPEAV?$basic_streambuf@DU?$char_traits@D@std@@@std@@XZ", (void*)&msvcp_basic_ios_rdbuf},
      {"?sbumpc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ", (void*)&msvcp_sb_sbumpc},
      {"?setbuf@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAPEAV12@PEAD_J@Z", (void*)&msvcp_sb_setbuf},
      {"?setg@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXPEAD00@Z", (void*)&msvcp_sb_setg},
      {"?setp@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXPEAD00@Z", (void*)&msvcp_sb_setp3},
      {"?setp@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXPEAD0@Z", (void*)&msvcp_sb_setp2},
      {"?setstate@?$basic_ios@DU?$char_traits@D@std@@@std@@QEAAXH_N@Z", (void*)&msvcp_basic_ios_setstate},
      {"?sgetc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ", (void*)&msvcp_sb_sgetc},
      {"?showmanyc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JXZ", (void*)&msvcp_sb_showmanyc},
      // Geometry Dash (run 63): basic_streambuf::snextc (x64 form).
      {"?snextc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ", (void*)&msvcp_sb_snextc},
      {"?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHD@Z", (void*)&msvcp_sb_sputc},
      {"?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAA_JPEBD_J@Z", (void*)&msvcp_sb_sputn},
      {"?tie@?$basic_ios@DU?$char_traits@D@std@@@std@@QEBAPEAV?$basic_ostream@DU?$char_traits@D@std@@@std@@XZ", (void*)&msvcp_basic_ios_tie},
      {"?xsgetn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JPEAD_J@Z", (void*)&msvcp_sb_xsgetn},
      {"?xsputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JPEBD_J@Z", (void*)&msvcp_sb_xsputn},
      {"_Cnd_broadcast", (void*)&msvcp_cnd_broadcast},
      // Nebula (run 18): chrono clock; the frequency must never be 0, the
      // guest divides by it (0xc0000094 at NebulaD11.exe+0x1aac on 0.2.45.0).
      {"_Query_perf_counter", (void*)&trt_msvcp_query_perf_counter},
      {"_Query_perf_frequency", (void*)&trt_msvcp_query_perf_frequency},
      {"_Cnd_signal", (void*)&msvcp_cnd_signal},
      {"_Cnd_wait", (void*)&msvcp_cnd_wait},
      {"_Cnd_init_in_situ", (void*)&msvcp_cnd_init_in_situ},
      {"_Cnd_destroy_in_situ", (void*)&msvcp_cnd_destroy_in_situ},
      {"_Cnd_timedwait", (void*)&msvcp_cnd_timedwait},

      // Core basic_streambuf<char> ctor/dtor + additional Wine/MSVC x64 forms
      {"??0?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAA@XZ", (void*)&msvcp_sb_ctor},
      {"??1?$basic_streambuf@DU?$char_traits@D@std@@@std@@UEAA@XZ", (void*)&msvcp_sb_dtor},
      {"??_E?$basic_streambuf@DU?$char_traits@D@std@@@std@@UEAAPEAXI@Z", (void*)&msvcp_sb_vector_dtor},
      {"??_E?$basic_ios@DU?$char_traits@D@std@@@std@@UEAAPEAXI@Z", (void*)&msvcp_basic_ios_vector_dtor},
      {"??_E?$basic_istream@DU?$char_traits@D@std@@@std@@UEAAPEAXI@Z", (void*)&msvcp_stream_vbase_vector_dtor},
      {"??_E?$basic_ostream@DU?$char_traits@D@std@@@std@@UEAAPEAXI@Z", (void*)&msvcp_stream_vbase_vector_dtor},
      {"??_E?$basic_iostream@DU?$char_traits@D@std@@@std@@UEAAPEAXI@Z", (void*)&msvcp_stream_vbase_vector_dtor},
      {"??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z", (void*)&msvcp_basic_iostream_ctor},
      {"??0?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z", (void*)&msvcp_basic_istream_ctor},
      {"??0?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N1@Z", (void*)&msvcp_basic_istream_ctor_init},
      {"??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z", (void*)&msvcp_basic_ostream_ctor},
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@N@Z", (void*)&msvcp_basic_ostream_print_double},
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@P6AAEAVios_base@1@AEAV21@@Z@Z", (void*)&msvcp_basic_ostream_print_func_ios_base},
      {"?clear@?$basic_ios@DU?$char_traits@D@std@@@std@@QEAAXH_N@Z", (void*)&msvcp_basic_ios_clear},
      {"?imbue@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAXAEBVlocale@2@@Z", (void*)&msvcp_sb_imbue},
      {"?in@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEAD3AEAPEAD@Z", (void*)&msvcp_codecvt_in},
      {"?out@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEAD3AEAPEAD@Z", (void*)&msvcp_codecvt_out},
      {"?pbackfail@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAHH@Z", (void*)&msvcp_sb_pbackfail},
      {"?rdbuf@?$basic_ios@DU?$char_traits@D@std@@@std@@QEBAPEAV?$basic_streambuf@DU?$char_traits@D@std@@@2@XZ", (void*)&msvcp_basic_ios_rdbuf},
      {"?read@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@PEAD_J@Z", (void*)&msvcp_basic_istream_read},
      {"?seekg@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@_JH@Z", (void*)&msvcp_basic_istream_seekg},
      {"?seekoff@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA?AV?$fpos@U_Mbstatet@@@2@_JHH@Z", (void*)&msvcp_sb_seekoff},
      {"?seekpos@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA?AV?$fpos@U_Mbstatet@@@2@V32@H@Z", (void*)&msvcp_sb_seekpos},
      {"?sync@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAHXZ", (void*)&msvcp_sb_sync},
      {"?tellg@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA?AV?$fpos@U_Mbstatet@@@2@XZ", (void*)&msvcp_basic_istream_tellg},
      {"?tie@?$basic_ios@DU?$char_traits@D@std@@@std@@QEBAPEAV?$basic_ostream@DU?$char_traits@D@std@@@2@XZ", (void*)&msvcp_basic_ios_tie},
      {"?uflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAHXZ", (void*)&msvcp_sb_uflow},
      {"?write@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@PEBD_J@Z", (void*)&msvcp_basic_ostream_write},

      // 38 telemetry gap symbols from /tmp/still-miss-msvcp140.txt (exact strings)
      {"??0?$basic_ios@DU?$char_traits@D@std@@@std@@IAE@XZ", (void*)&msvcp_basic_ios_ctor},
      {"??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@std@@@Z", (void*)&msvcp_basic_iostream_ctor},
      {"??0?$basic_istream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z", (void*)&msvcp_basic_istream_ctor},
      {"??0?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z", (void*)&msvcp_basic_istream_ctor_simple},
      {"??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z", (void*)&msvcp_basic_ostream_ctor},
      {"??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z", (void*)&msvcp_basic_ostream_ctor_simple},
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@N@Z", (void*)&msvcp_basic_ostream_print_double},
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@P6AAAVios_base@1@AAV21@@Z@Z", (void*)&msvcp_basic_ostream_print_func_ios_base},
      {"?_Lock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAEXXZ", (void*)&msvcp_sb_lock},
      {"?_MP_Add@std@@YAXQEA_K_K@Z", (void*)&msvcp_mp_add},
      {"?_MP_Get@std@@YA_KQEA_K@Z", (void*)&msvcp_mp_get},
      {"?_MP_Mul@std@@YAXQEA_K_K1@Z", (void*)&msvcp_mp_mul},
      {"?_MP_Rem@std@@YAXQEA_K_K@Z", (void*)&msvcp_mp_rem},
      {"?_Osfx@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEXXZ", (void*)&msvcp_basic_ostream_osfx},
      {"?_Unlock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAEXXZ", (void*)&msvcp_sb_unlock},
      {"?_Xlength_error@std@@YAXPBD@Z", (void*)&msvcp_xlength_error},
      {"?_Xlength_error@std@@YAXPEBD@Z", (void*)&msvcp_xlength_error},
      {"?clear@?$basic_ios@DU?$char_traits@D@std@@@std@@QAEXH_N@Z", (void*)&msvcp_basic_ios_clear},
      {"?flush@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV12@XZ", (void*)&msvcp_basic_ostream_flush},
      {"?imbue@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEXABVlocale@2@@Z", (void*)&msvcp_sb_imbue},
      {"?in@?$codecvt@DDU_Mbstatet@@@std@@QBEHAAU_Mbstatet@@PBD1AAPBDPAD3AAPAD@Z", (void*)&msvcp_codecvt_in},
      {"?out@?$codecvt@DDU_Mbstatet@@@std@@QBEHAAU_Mbstatet@@PBD1AAPBDPAD3AAPAD@Z", (void*)&msvcp_codecvt_out},
      {"?pbackfail@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHH@Z", (void*)&msvcp_sb_pbackfail},
      {"?rdbuf@?$basic_ios@DU?$char_traits@D@std@@@std@@QEBAPEAV?$basic_streambuf@DU?$char_traits@D@std@@@std@@XZ", (void*)&msvcp_basic_ios_rdbuf},
      {"?read@?$basic_istream@DU?$char_traits@D@std@@@std@@QAEAAV12@PAD_J@Z", (void*)&msvcp_basic_istream_read},
      {"?seekg@?$basic_istream@DU?$char_traits@D@std@@@std@@QAEAAV12@_JH@Z", (void*)&msvcp_basic_istream_seekg},
      {"?seekoff@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE?AV?$fpos@U_Mbstatet@@@2@_JHH@Z", (void*)&msvcp_sb_seekoff},
      {"?seekpos@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE?AV?$fpos@U_Mbstatet@@@2@V32@H@Z", (void*)&msvcp_sb_seekpos},
      {"?setbuf@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEPAV12@PAD_J@Z", (void*)&msvcp_sb_setbuf},
      {"?setprecision@std@@YA?AU?$_Smanip@_J@1@_J@Z", (void*)&msvcp_setprecision},
      {"?setstate@?$basic_ios@DU?$char_traits@D@std@@@std@@QAEXH_N@Z", (void*)&msvcp_basic_ios_setstate},
      {"?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHD@Z", (void*)&msvcp_sb_sputc},
      {"?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAE_JPBD_J@Z", (void*)&msvcp_sb_sputn},
      {"?sync@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHXZ", (void*)&msvcp_sb_sync},
      {"?tellg@?$basic_istream@DU?$char_traits@D@std@@@std@@QAE?AV?$fpos@U_Mbstatet@@@2@XZ", (void*)&msvcp_basic_istream_tellg},
      {"?tie@?$basic_ios@DU?$char_traits@D@std@@@std@@QEBAPEAV?$basic_ostream@DU?$char_traits@D@std@@@std@@XZ", (void*)&msvcp_basic_ios_tie},
      {"?uflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHXZ", (void*)&msvcp_sb_uflow},
      {"?write@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV12@PBD_J@Z", (void*)&msvcp_basic_ostream_write},

      // run20: the last 14 MSVCP140 imports NebulaD11.exe (0.2.45.0) could not
      // resolve; the loader synthesized stubs and the guest faulted 0xc0000005
      // at whichever missing symbol it reached first (ledger offsets 0x5b07b0,
      // 0x5b0800, 0x33fe, 0xc96a0, 0x11f24e — one root cause). Exact win64
      // names from /tmp/wine_msvcp140.spec @ 42c95e676ec8.
      // iostream remainder (Wine ios.c/locale.c)
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@H@Z", (void*)&msvcp_basic_ostream_print_int},
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@_J@Z", (void*)&msvcp_basic_ostream_print_int64},
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z", (void*)&msvcp_basic_ostream_print_streambuf},
      {"??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@AEAI@Z", (void*)&msvcp120_basic_istream_read_uint},
      {"?bad@ios_base@std@@QEBA_NXZ", (void*)&msvcp_ios_base_bad},
      {"?gcount@?$basic_istream@DU?$char_traits@D@std@@@std@@QEBA_JXZ", (void*)&msvcp_basic_istream_gcount},
      {"?seekg@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@V?$fpos@U_Mbstatet@@@2@@Z", (void*)&msvcp_basic_istream_seekg_fpos},
      // rdbuf SET overload; the repo already registers the msvcp120-era
      // namespace-qualified variant alongside the spec form for rdbuf get.
      {"?rdbuf@?$basic_ios@DU?$char_traits@D@std@@@std@@QEAAPEAV?$basic_streambuf@DU?$char_traits@D@std@@@2@PEAV32@@Z", (void*)&msvcp_basic_ios_rdbuf_set},
      {"?rdbuf@?$basic_ios@DU?$char_traits@D@std@@@std@@QEAAPEAV?$basic_streambuf@DU?$char_traits@D@std@@@std@@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@std@@@Z", (void*)&msvcp_basic_ios_rdbuf_set},
      // DATA exports: std::clog (Wine ios.c:15535) and ctype<char>::id
      // (Wine locale.c:1611). Both are distinct live objects, not aliases of
      // cerr / codecvt<wchar>::id.
      {"?clog@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A", (void*)g_pe64_msvcp140_clog_buf},
      {"?id@?$ctype@D@std@@2V0locale@2@A", (void*)&g_pe64_msvcp140_ctype_char_id},
      // condition variables: thread-exit release queue (Wine misc.c:915-1013)
      {"_Cnd_register_at_thread_exit", (void*)&msvcp_cnd_register_at_thread_exit},
      {"_Cnd_unregister_at_thread_exit", (void*)&msvcp_cnd_unregister_at_thread_exit},
      // std::exception_ptr reference transfer (Wine msvcrt/exception_ptr.c)
      {"?__ExceptionPtrAssign@@YAXPEAXPEBX@Z", (void*)&msvcp_exception_ptr_assign},
      {"?__ExceptionPtrCopyException@@YAXPEAXPEBX1@Z", (void*)&msvcp_exception_ptr_copy_exception},

      // run20: the Concurrency Runtime details group (15 symbols, the remainder
      // of NebulaD11.exe 0.2.45.0's 48-symbol MSVCP140 gap list after the
      // iostream/exception_ptr lane above). Exact win64 names from
      // /tmp/wine_msvcp140.spec @ 42c95e676ec8; the telemetry strings were cut
      // at 96 chars, which is why _CallInContext's trailing `_N` was missing.
      // Wine dlls/concrt140/details.c semantics (see the helpers above).
      {"??0task_continuation_context@Concurrency@@AEAA@XZ", (void*)&msvcp_concrt_task_continuation_context_ctor},
      {"?GetCurrentThreadId@platform@details@Concurrency@@YAJXZ", (void*)&msvcp_concrt_get_current_thread_id},
      {"?ReportUnhandledError@_ExceptionHolder@details@Concurrency@@AEAAXXZ", (void*)&msvcp_concrt_report_unhandled_error},
      {"?_CallInContext@_ContextCallback@details@Concurrency@@QEBAXV?$function@$$A6AXXZ@std@@_N@Z", (void*)&msvcp_concrt_context_callback_call_in_context},
      {"?_Capture@_ContextCallback@details@Concurrency@@AEAAXXZ", (void*)&msvcp_concrt_context_callback_capture},
      {"?_Reset@_ContextCallback@details@Concurrency@@AEAAXXZ", (void*)&msvcp_concrt_context_callback_reset},
      {"?_LogCancelTask@_TaskEventLogger@details@Concurrency@@QEAAXXZ", (void*)&msvcp_concrt_log_cancel_task},
      {"?_LogScheduleTask@_TaskEventLogger@details@Concurrency@@QEAAX_N@Z", (void*)&msvcp_concrt_log_schedule_task},
      {"?_LogTaskCompleted@_TaskEventLogger@details@Concurrency@@QEAAXXZ", (void*)&msvcp_concrt_log_task_completed},
      {"?_LogTaskExecutionCompleted@_TaskEventLogger@details@Concurrency@@QEAAXXZ", (void*)&msvcp_concrt_log_task_execution_completed},
      {"?_LogWorkItemCompleted@_TaskEventLogger@details@Concurrency@@QEAAXXZ", (void*)&msvcp_concrt_log_work_item_completed},
      {"?_LogWorkItemStarted@_TaskEventLogger@details@Concurrency@@QEAAXXZ", (void*)&msvcp_concrt_log_work_item_started},
      {"?_Release_chore@details@Concurrency@@YAXPEAU_Threadpool_chore@12@@Z", (void*)&msvcp_concrt_release_chore},
      {"?_ReportUnobservedException@details@Concurrency@@YAXXZ", (void*)&msvcp_concrt_report_unobserved_exception},
      {"?_Schedule_chore@details@Concurrency@@YAHPEAU_Threadpool_chore@12@@Z", (void*)&msvcp_concrt_schedule_chore},

      // ---- run34: Geometry Dash MSVCP140 gap batch (32 symbols + 2 iostream forms) ----
      // _Lockit (scoped lock; fixed-VA host recursive mutex per kind)
      {"??0_Lockit@std@@QEAA@H@Z", (void*)&msvcp_lockit_ctor},
      {"??1_Lockit@std@@QEAA@XZ", (void*)&msvcp_lockit_dtor},
      // basic_istream<char>::operator>> (float / ios_base manipulator)
      {"??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@AEAF@Z", (void*)&msvcp_basic_istream_read_float},
      // run108: real MSVC mangling ends AEAV21@@Z@Z (cf. ostream twin
      // above); the AEAV21@Z@Z form registered in run34 never matched a
      // real import, so Geometry Dash still reported it missing on
      // 0.2.52.0. Correct name first, run34 name kept as a harmless alias.
      {"??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@P6AAEAVios_base@1@AEAV21@@Z@Z", (void*)&msvcp_basic_istream_read_manip},
      {"??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@P6AAEAVios_base@1@AEAV21@Z@Z", (void*)&msvcp_basic_istream_read_manip},
      // codecvt<char> (identity conversion) + codecvt<char> vtable DATA export
      {"?_Getcat@?$codecvt@DDU_Mbstatet@@@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", (void*)&msvcp_codecvt_char_getcat},
      {"?always_noconv@codecvt_base@std@@QEBA_NXZ", (void*)&msvcp_codecvt_base_always_noconv},
      {"?unshift@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEAD1AEAPEAD@Z", (void*)&msvcp_codecvt_char_unshift},
      {"?id@?$codecvt@DDU_Mbstatet@@@std@@2V0locale@2@A", (void*)&g_pe64_msvcp140_codecvt_char_id},
      {"??_7?$codecvt@DDU_Mbstatet@@@std@@6B@", (void*)g_pe64_vtable_codecvt_char},
      // locale: global _Locimp + locale::id::_Id_cnt DATA export
      {"?_Getgloballocale@locale@std@@CAPEAV_Locimp@12@XZ", (void*)&msvcp_locale_getgloballocale},
      {"?_Id_cnt@id@locale@std@@0HA", (void*)&g_pe64_msvcp140_locale_id_cnt},
      // throw helpers (mirror _Xlength_error: log, then _CxxThrowException)
      {"?_Throw_Cpp_error@std@@YAXH@Z", (void*)&msvcp_throw_cpp_error},
      {"?_Xout_of_range@std@@YAXPEBD@Z", (void*)&msvcp_xout_of_range},
      // basic_ios<wchar_t>::clear (char-agnostic)
      {"?clear@?$basic_ios@_WU?$char_traits@_W@std@@@std@@QEAAXH_N@Z", (void*)&msvcp_basic_ios_clear},
      // Sweep #2: Rigs of Rods (code-11) & ElyPrismLauncher (code-11)
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@PEBX@Z", (void*)&msvcp_basic_ostream_print_ptr},
      // run392 (Rigs of Rods code-11): these five existed only in the
      // msvcp120 table; a guest importing them from MSVCP140.dll failed
      // to bind. Same impls / cout buffer as the 120 registrations.
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@P6AAEAV01@AEAV01@@Z@Z", (void*)&msvcp120_basic_ostream_print_func_ostream},
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@_N@Z", (void*)&msvcp120_basic_ostream_print_bool},
      {"?cout@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A", (void*)g_pe64_msvcp120_cout_buf},
      {"?put@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@D@Z", (void*)&msvcp120_basic_ostream_put},
      {"?widen@?$basic_ios@DU?$char_traits@D@std@@@std@@QEBADD@Z", (void*)&msvcp120_basic_ios_widen},
      {"?rdstate@ios_base@std@@QEBAHXZ", (void*)&msvcp_ios_base_rdstate},
      {"?pubsetbuf@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAPEAV12@PEAD_J@Z", (void*)&msvcp_basic_streambuf_pubsetbuf},
      // ios_base state accessors
      {"?eof@ios_base@std@@QEBA_NXZ", (void*)&msvcp_ios_base_eof},
      {"?fail@ios_base@std@@QEBA_NXZ", (void*)&msvcp_ios_base_fail},
      {"?good@ios_base@std@@QEBA_NXZ", (void*)&msvcp_ios_base_good},
      // Geometry Dash (run 63): ios_base::operator bool == !fail().
      {"??Bios_base@std@@QEBA_NXZ", (void*)&msvcp_ios_base_op_bool},
      {"?flags@ios_base@std@@QEBAHXZ", (void*)&msvcp_ios_base_flags},
      {"?width@ios_base@std@@QEAA_J_J@Z", (void*)&msvcp_ios_base_width_set},
      {"?width@ios_base@std@@QEBA_JXZ", (void*)&msvcp_ios_base_width_get},
      {"?setf@ios_base@std@@QEAAHHH@Z", (void*)&msvcp_ios_base_setf},
      // basic_istream<wchar_t> (element size 2)
      {"?gcount@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEBA_JXZ", (void*)&msvcp_basic_istream_gcount_w},
      {"?read@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@PEA_W_J@Z", (void*)&msvcp_basic_istream_read_w},
      {"?seekg@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@_JH@Z", (void*)&msvcp_basic_istream_seekg_w},
      {"?seekg@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@V?$fpos@U_Mbstatet@@@2@@Z", (void*)&msvcp_basic_istream_seekg_fpos_w},
      {"?tellg@?$basic_istream@_WU?$char_traits@_W@std@@@std@@QEAA?AV?$fpos@U_Mbstatet@@@2@XZ", (void*)&msvcp_basic_istream_tellg_w},
      // basic_ostream<wchar_t>::write
      {"?write@?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@PEB_W_J@Z", (void*)&msvcp_basic_ostream_write_w},
      // concurrency primitives (real _Cnd_/_Mtx_ infra; _Thrd_id/_Thrd_join)
      {"_Cnd_do_broadcast_at_thread_exit", (void*)&msvcp_cnd_do_broadcast_at_thread_exit},
      {"_Mtx_lock", (void*)&msvcp_mtx_lock},
      {"_Mtx_unlock", (void*)&msvcp_mtx_unlock},
      {"_Thrd_id", (void*)&msvcp_thrd_id},
      {"_Thrd_join", (void*)&msvcp_thrd_join},
      // basic_iostream<char> bool-init ctors (safety net; matches the
      // istream/ostream @_N@Z/@_N1@Z forms already in the table)
      {"??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z", (void*)&msvcp_basic_iostream_ctor_bool},
      {"??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N1@Z", (void*)&msvcp_basic_iostream_ctor_bool2},
      // run53 (Spider-Man): the 46 missing imports from the 0.2.51.0
      // guest_exit code 1 record. Thread/mutex/once/error primitives are new
      // implementations above; the locale/iostream entries alias
      // implementations that already exist (msvcp120 table / core inc) under
      // the MSVCP140 manglings the game uses. The two time_put imports
      // (_Getcat, put) are NOT here: time_put has no facet implementation in
      // the bridge yet; only its id DATA export below.
      // _Mtx_/_Cnd_ heap + in-situ forms
      {"_Mtx_init_in_situ", (void*)&msvcp_mtx_init_in_situ},
      {"_Mtx_init", (void*)&msvcp_mtx_init},
      {"_Mtx_destroy_in_situ", (void*)&msvcp_mtx_destroy_in_situ},
      {"_Mtx_destroy", (void*)&msvcp_mtx_destroy},
      {"_Mtx_current_owns", (void*)&msvcp_mtx_current_owns},
      {"_Cnd_init", (void*)&msvcp_cnd_init},
      {"_Cnd_destroy", (void*)&msvcp_cnd_destroy},
      // _Thrd_ (join/id/lock/unlock were already registered)
      {"_Thrd_start", (void*)&msvcp_thrd_start},
      {"_Thrd_detach", (void*)&msvcp_thrd_detach},
      {"_Thrd_hardware_concurrency", (void*)&msvcp_thrd_hardware_concurrency},
      {"_Thrd_yield", (void*)&msvcp_thrd_yield},
      // run54 (Old School RuneScape): the 21 MSVCP140 imports the 0.2.47.0
      // code-51 record still lacked after run53. Thread sleep, invalid
      // argument, istream>>(int) / ostream<<(ulong), basic_ios::imbue,
      // _Locinfo, locale::facet + vftables, locale::classic, ctype/time_get
      // facets (_Getcat, get, id), _Raise_handler, __ExceptionPtr*.
      {"_Thrd_sleep", (void*)&msvcp_thrd_sleep},
      {"?_Xinvalid_argument@std@@YAXPEBD@Z", (void*)&msvcp_xinvalid_argument},
      {"??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@AEAH@Z", (void*)&msvcp120_basic_istream_read_int},
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@K@Z", (void*)&msvcp120_basic_ostream_print_uint},
      {"?imbue@?$basic_ios@DU?$char_traits@D@std@@@std@@QEAA?AVlocale@2@AEBV32@@Z", (void*)&msvcp_basic_ios_imbue},
      {"??0_Locinfo@std@@QEAA@PEBD@Z", (void*)&msvcp_locinfo_ctor},
      {"??1_Locinfo@std@@QEAA@XZ", (void*)&msvcp_locinfo_dtor},
      {"??0facet@locale@std@@IEAA@_K@Z", (void*)&msvcp_locale_facet_ctor},
      {"??_7facet@locale@std@@6B@", (void*)g_pe64_vtable_facet},
      {"??_7_Facet_base@std@@6B@", (void*)g_pe64_vtable_facet_base},
      {"?classic@locale@std@@SAAEBV12@XZ", (void*)&msvcp_locale_classic},
      {"?tolower@?$ctype@D@std@@QEBADD@Z", (void*)&msvcp_ctype_do_tolower},
      {"?_Getcat@?$ctype@D@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", (void*)&msvcp_ctype_char_getcat},
      {"?_Getcat@?$time_get@DV?$istreambuf_iterator@DU?$char_traits@D@std@@@std@@@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", (void*)&msvcp_time_get_char_getcat},
      {"?get@?$time_get@DV?$istreambuf_iterator@DU?$char_traits@D@std@@@std@@@std@@QEBA?AV?$istreambuf_iterator@DU?$char_traits@D@std@@@2@V32@0AEAVios_base@2@AEAHPEAUtm@@D@Z", (void*)&msvcp_time_get_get},
      {"?id@?$time_get@DV?$istreambuf_iterator@DU?$char_traits@D@std@@@std@@@std@@2V0locale@2@A", (void*)&g_pe64_msvcp140_time_get_char_id},
      {"?_Raise_handler@std@@3P6AXAEBVexception@stdext@@@ZEA", (void*)&g_pe64_msvcp_raise_handler},
      {"?__ExceptionPtrCopy@@YAXPEAXPEBX@Z", (void*)&msvcp_exception_ptr_copy},
      {"?__ExceptionPtrCreate@@YAXPEAX@Z", (void*)&msvcp_exception_ptr_create},
      {"?__ExceptionPtrDestroy@@YAXPEAX@Z", (void*)&msvcp_exception_ptr_destroy_fn},
      {"?__ExceptionPtrRethrow@@YAXPEBX@Z", (void*)&msvcp_exception_ptr_rethrow},
      {"?__ExceptionPtrToBool@@YA_NPEBX@Z", (void*)&msvcp_exception_ptr_to_bool},
      // shared_ptr spin lock + call_once
      {"_Lock_shared_ptr_spin_lock", (void*)&msvcp_lock_shared_ptr_spin_lock},
      {"_Unlock_shared_ptr_spin_lock", (void*)&msvcp_unlock_shared_ptr_spin_lock},
      {"_Execute_once", (void*)&msvcp_execute_once},
      // error maps + throw helpers + xtime
      {"?_Winerror_map@std@@YAHH@Z", (void*)&msvcp_winerror_map},
      {"?_Winerror_message@std@@YAKKPEADK@Z", (void*)&msvcp_winerror_message},
      {"?_Syserror_map@std@@YAPEBDH@Z", (void*)&msvcp_syserror_map},
      {"?_Throw_C_error@std@@YAXH@Z", (void*)&msvcp_throw_c_error},
      {"?_Xbad_alloc@std@@YAXXZ", (void*)&msvcp_xbad_alloc},
      {"_Xtime_get_ticks", (void*)&msvcp_xtime_get_ticks},
      // locale: aliases to the msvcp120 implementations
      {"?_New_Locimp@_Locimp@locale@std@@CAPEAV123@AEBV123@@Z", (void*)&msvcp120_locimp_new_copy},
      {"?_Addfac@_Locimp@locale@std@@AEAAXPEAVfacet@23@_K@Z", (void*)&msvcp120_locimp_addfac},
      {"?_Decref@facet@locale@std@@UEAAPEAV_Facet_base@3@XZ", (void*)&msvcp120_locale_facet_decref},
      {"?_Incref@facet@locale@std@@UEAAXXZ", (void*)&msvcp120_locale_facet_incref},
      {"?uncaught_exception@std@@YA_NXZ", (void*)&msvcp_uncaught_exception},
      {"?_Init@locale@std@@CAPEAV_Locimp@12@_N@Z", (void*)&msvcp_locale_init},
      {"??Bid@locale@std@@QEAA_KXZ", (void*)&msvcp_locale_id_op},
      // codecvt<wchar_t,char,_Mbstatet>: aliases to the _WDH implementations
      // (same binary ABI: the state is passed by pointer and ignored).
      {"?_Getcat@?$codecvt@_WDU_Mbstatet@@@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", (void*)&msvcp120_codecvt_wchar_getcat},
      {"?id@?$codecvt@_WDU_Mbstatet@@@std@@2V0locale@2@A", (void*)&g_pe64_msvcp140_codecvt_wchar_id},
      {"??0?$codecvt@_WDU_Mbstatet@@@std@@QEAA@_K@Z", (void*)&msvcp120_codecvt_wchar_ctor},
      {"??1?$codecvt@_WDU_Mbstatet@@@std@@MEAA@XZ", (void*)&msvcp120_codecvt_wchar_dtor},
      {"?in@?$codecvt@_WDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEA_W3AEAPEA_W@Z", (void*)&msvcp120_codecvt_wchar_in},
      {"?out@?$codecvt@_WDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEB_W1AEAPEB_WPEAD3AEAPEAD@Z", (void*)&msvcp120_codecvt_wchar_out},
      // iostream operators + manipulators
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@I@Z", (void*)&msvcp120_basic_ostream_print_uint},
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@_K@Z", (void*)&msvcp120_basic_ostream_print_ulonglong},
      {"??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@AEAM@Z", (void*)&msvcp120_basic_istream_read_float},
      {"??4?$_Yarn@D@std@@QEAAAEAV01@PEBD@Z", (void*)&msvcp120_yarn_assign_cstr},
      {"?setw@std@@YA?AU?$_Smanip@_J@1@_J@Z", (void*)&msvcp_setw},
      {"?getloc@ios_base@std@@QEBA?AVlocale@2@XZ", (void*)&msvcp_ios_base_getloc},
      // time_put facet id (DATA only; _Getcat/put have no implementation yet)
      {"?id@?$time_put@DV?$ostreambuf_iterator@DU?$char_traits@D@std@@@std@@@std@@2V0locale@2@A", (void*)&g_pe64_msvcp140_time_put_char_id},
      // ---- Queued telemetry MSVCP140 batch (NBA 2K20, Spider-Man, Metro 2033, OpenTTD, OSRS) ----
      {"??_7ios_base@std@@6B@", (void*)g_pe64_vtable_ios_base},
      {"??1ios_base@std@@UEAA@XZ", (void*)&msvcp_ios_base_dtor},
      {"?_Ios_base_dtor@ios_base@std@@CAXPEAV12@@Z", (void*)&msvcp_ios_base_dtor_static},
      {"??7ios_base@std@@QEBA_NXZ", (void*)&msvcp_ios_base_op_not},
      {"?peek@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAHXZ", (void*)&msvcp_basic_istream_peek},
      {"?__ExceptionPtrCurrentException@@YAXPEAX@Z", (void*)&msvcp_exception_ptr_current},
      {"?_Xruntime_error@std@@YAXPEBD@Z", (void*)&msvcp_xruntime_error},
      {"?_Throw_future_error@std@@YAXAEBVerror_code@1@@Z", (void*)&msvcp_throw_future_error},
      {"?_Rethrow_future_exception@std@@YAXVexception_ptr@1@@Z", (void*)&msvcp_rethrow_future_exception},
      {"?_Execute_once@std@@YAHAEAUonce_flag@1@P6AHPEAX1PEAPEAX@Z1@Z", (void*)&msvcp_execute_once},
      {"?_Fiopen@std@@YAPEAU_iobuf@@PEB_WHH@Z", (void*)&msvcp__Fiopen_w},
      {"??0_Locinfo@std@@QEAA@HPEBD@Z", (void*)&msvcp_locinfo_ctor_cat},
      {"?_Getname@_Locinfo@std@@QEBAPEBDXZ", (void*)&msvcp_locinfo_getname},
      {"?_W_Getmonths@_Locinfo@std@@QEBAPEBGXZ", (void*)&msvcp_locinfo_w_getmonths},
      {"?_W_Getdays@_Locinfo@std@@QEBAPEBGXZ", (void*)&msvcp_locinfo_w_getdays},
      {"?_Getcvt@_Locinfo@std@@QEBA?AU_Cvtvec@@XZ", (void*)&msvcp_locinfo_getcvt},
      {"_Mbrtowc", (void*)&msvcp__Mbrtowc},
      {"?_New_Locimp@_Locimp@locale@std@@CAPEAV123@_N@Z", (void*)&msvcp_locimp_new_bool},
      {"?_Makeloc@_Locimp@locale@std@@CAPEAV123@AEBV_Locinfo@3@HPEAV123@PEBV23@@Z", (void*)&msvcp_locimp_makeloc},
      {"?id@?$time_get@DV?$istreambuf_iterator@DU?$char_traits@D@std@@@std@@@std@@2V0locale@2@A", (void*)&g_pe64_msvcp140_time_get_char_id},
      {"?_Getcat@?$time_get@DV?$istreambuf_iterator@DU?$char_traits@D@std@@@std@@@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", (void*)&msvcp_time_get_getcat},
      {"?get@?$time_get@DV?$istreambuf_iterator@DU?$char_traits@D@std@@@std@@@std@@QEBA?AV?$istreambuf_iterator@DU?$char_traits@D@std@@@2@V32@0AEAVios_base@2@AEAHPEAUtm@@DD@Z", (void*)&msvcp_time_get_get_mod},
      {"?_Getcat@?$time_put@DV?$ostreambuf_iterator@DU?$char_traits@D@std@@@std@@@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", (void*)&msvcp_time_put_getcat},
      {"?put@?$time_put@DV?$ostreambuf_iterator@DU?$char_traits@D@std@@@std@@@std@@QEBA?AV?$ostreambuf_iterator@DU?$char_traits@D@std@@@2@V32@AEAVios_base@2@DPEBUtm@@DD@Z", (void*)&msvcp_time_put_put},
      {"?id@?$ctype@_W@std@@2V0locale@2@A", (void*)&g_pe64_msvcp140_ctype_wchar_id},
      {"?_Getcat@?$ctype@_W@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", (void*)&msvcp_ctype_wchar_getcat},
      {"?widen@?$ctype@_W@std@@QEBA_WD@Z", (void*)&msvcp_ctype_wchar_widen},
      {"??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ", (void*)&msvcp_sb_w_ctor},
      {"??1?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAA@XZ", (void*)&msvcp_sb_w_dtor},
      {"?sputc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAAG_W@Z", (void*)&msvcp_sb_w_sputc},
      {"?_Pninc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAPEA_WXZ", (void*)&msvcp_sb_w_pninc},
      {"??1?$basic_ios@_WU?$char_traits@_W@std@@@std@@UEAA@XZ", (void*)&msvcp_basic_ios_dtor},
      {"?setstate@?$basic_ios@_WU?$char_traits@_W@std@@@std@@QEAAXH_N@Z", (void*)&msvcp_basic_ios_setstate},
      {"??0?$basic_ios@_WU?$char_traits@_W@std@@@std@@IEAA@XZ", (void*)&msvcp_basic_ios_ctor},
      {"?_Osfx@?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAXXZ", (void*)&msvcp_basic_ostream_osfx},
      {"??6?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@M@Z", (void*)&msvcp_basic_ostream_w_print_float},
      {"?flush@?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@XZ", (void*)&msvcp_basic_ostream_flush},
      {"??0?$basic_iostream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@@Z", (void*)&msvcp_basic_iostream_ctor},
      {"??1?$basic_iostream@_WU?$char_traits@_W@std@@@std@@UEAA@XZ", (void*)&msvcp_stream_dtor},
      {"?_Lock@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAAXXZ", (void*)&msvcp_sb_lock},
      {"?_Unlock@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAAXXZ", (void*)&msvcp_sb_unlock},
      {"?imbue@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAXAEBVlocale@2@@Z", (void*)&msvcp_sb_w_imbue},
      {"?setbuf@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAPEAV12@PEA_W_J@Z", (void*)&msvcp_sb_w_setbuf},
      {"?showmanyc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAA_JXZ", (void*)&msvcp_sb_w_showmanyc},
      {"?sync@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAHXZ", (void*)&msvcp_sb_w_sync},
      {"?uflow@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAGXZ", (void*)&msvcp_sb_w_uflow},
      {"?xsgetn@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAA_JPEA_W_J@Z", (void*)&msvcp_sb_w_xsgetn},
      {"?xsputn@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAA_JPEB_W_J@Z", (void*)&msvcp_sb_w_xsputn},
      {"?sputn@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAA_JPEB_W_J@Z", (void*)&msvcp_sb_w_sputn},
      {"??6?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV01@_K@Z", (void*)&msvcp_basic_ostream_w_print_ulonglong},
      {"?id@?$numpunct@D@std@@2V0locale@2@A", (void*)&g_pe64_msvcp140_numpunct_char_id},
      // ---- PE32 (x86) wide iostream / locale / _Fiopen / numpunct (BackyardBaseball01) ----
      {"??0?$basic_ios@_WU?$char_traits@_W@std@@@std@@IAE@XZ", (void*)&msvcp_basic_ios_ctor},
      {"??0?$basic_iostream@_WU?$char_traits@_W@std@@@std@@QAE@PAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@@Z", (void*)&msvcp_basic_iostream_ctor},
      {"??0?$basic_iostream@_WU?$char_traits@_W@std@@@std@@QAE@PAV?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@@Z", (void*)&msvcp_basic_iostream_ctor},
      {"??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IAE@XZ", (void*)&msvcp_sb_w_ctor},
      {"??1?$basic_ios@_WU?$char_traits@_W@std@@@std@@UAE@XZ", (void*)&msvcp_basic_ios_dtor},
      {"??1?$basic_iostream@_WU?$char_traits@_W@std@@@std@@UAE@XZ", (void*)&msvcp_stream_dtor},
      {"??1?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UAE@XZ", (void*)&msvcp_sb_w_dtor},
      {"??6?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QAEAAV01@_K@Z", (void*)&msvcp_basic_ostream_w_print_ulonglong},
      {"?_Fiopen@std@@YAPAU_iobuf@@PB_WHH@Z", (void*)&msvcp__Fiopen_w},
      {"?_Getcat@?$ctype@_W@std@@SAIPAPBVfacet@locale@2@PBV42@@Z", (void*)&msvcp_ctype_wchar_getcat},
      {"?_Getcvt@_Locinfo@std@@QBE?AU_Cvtvec@@XZ", (void*)&msvcp_locinfo_getcvt},
      {"?_Init@locale@std@@CAPAV_Locimp@12@_N@Z", (void*)&msvcp_locale_init},
      {"?_Lock@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UAEXXZ", (void*)&msvcp_sb_lock},
      {"?_Osfx@?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QAEXXZ", (void*)&msvcp_basic_ostream_osfx},
      {"?_Unlock@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UAEXXZ", (void*)&msvcp_sb_unlock},
      {"?flush@?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QAEAAV12@XZ", (void*)&msvcp_basic_ostream_flush},
      {"?getloc@ios_base@std@@QBE?AVlocale@2@XZ", (void*)&msvcp_ios_base_getloc},
      {"?imbue@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MAEXABVlocale@2@@Z", (void*)&msvcp_sb_w_imbue},
      {"?setbuf@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MAEPAV12@PA_W_J@Z", (void*)&msvcp_sb_w_setbuf},
      {"?showmanyc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MAE_JXZ", (void*)&msvcp_sb_w_showmanyc},
      {"?sputc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QAEG_W@Z", (void*)&msvcp_sb_w_sputc},
      {"?sputn@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QAE_JPB_W_J@Z", (void*)&msvcp_sb_w_sputn},
      {"?sync@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MAEHXZ", (void*)&msvcp_sb_w_sync},
      {"?uflow@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MAEGXZ", (void*)&msvcp_sb_w_uflow},
      {"?unshift@?$codecvt@DDU_Mbstatet@@@std@@QBEHAAU_Mbstatet@@PAD1AAPAD@Z", (void*)&msvcp_codecvt_char_unshift},
      {"?widen@?$ctype@_W@std@@QBE_WD@Z", (void*)&msvcp_ctype_wchar_widen},
      {"?xsgetn@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MAE_JPA_W_J@Z", (void*)&msvcp_sb_w_xsgetn},
      {"?xsputn@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MAE_JPB_W_J@Z", (void*)&msvcp_sb_w_xsputn},
      {"?seekp@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@V?$fpos@U_Mbstatet@@@2@@Z", (void*)&msvcp_basic_ostream_seekp_fpos},
      {"?tellp@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAA?AV?$fpos@U_Mbstatet@@@2@XZ", (void*)&msvcp120_basic_ostream_tellp},
  };
  const int n = (int)(sizeof(k_msvcp140_fns) / sizeof(k_msvcp140_fns[0]));
  pe64_ensure_msvcp120_std_streams();  // cout/cerr/clog DATA exports must be live
  static const trt_named_fn special_math[] = {
      {"__std_smf_hypot3f", (void*)&msvcp_hypot3f},
  };
  static const trt_named_fn pmr_fns[] = {
      {"_Aligned_get_default_resource", (void*)&msvcp140_1_aligned_get_default_resource},
      {"_Unaligned_get_default_resource", (void*)&msvcp140_1_aligned_get_default_resource},
  };
  trt_module_register("msvcp140_1.dll", TRT_ROUTE_SYSTEM, pmr_fns, 2);
  trt_module_register("msvcp140_1_app.dll", TRT_ROUTE_SYSTEM, pmr_fns, 2);
  trt_module_register("msvcp140_2.dll", TRT_ROUTE_SYSTEM, special_math, 1);
  trt_module_register("msvcp140_2_app.dll", TRT_ROUTE_SYSTEM, special_math, 1);
  trt_module_register("msvcp140.dll", TRT_ROUTE_SYSTEM, k_msvcp140_fns, n);
  trt_module_register("msvcp140_app.dll", TRT_ROUTE_SYSTEM, k_msvcp140_fns, n);
  return 0;
}

// ---- Wine-port module 3: msvcp120 iostream / locale / DATA table -----------
// Full untruncated mangled names for all 43 telemetry symbols (x86 forms +
// corresponding PE64 QEAA/IEAA/MEAA/QEBA/PEBD/PEAV/_K forms). Registered as
// TRT_ROUTE_SYSTEM (same pattern as msvcp140).
static void TRT_GUEST_ABI msvcp100_orphan_all(void* self) { (void)self; }
static void TRT_GUEST_ABI msvcp100_swap_all(void* self, void* other) { (void)self; (void)other; }
static void* TRT_GUEST_ABI msvcp120_locale_id_ctor(void* self, u32 val) {
  if (self) { *static_cast<u32*>(self) = val; }
  return self;
}
static u32 TRT_GUEST_ABI msvcp100_numeric_limits_uint_max(void) { return 0xFFFFFFFFu; }
static float TRT_GUEST_ABI msvcp100_numeric_limits_flt_max(void) { return 3.402823466e+38f; }
extern "C" int trt_bridge_register_msvcp120(void) {
  pe64_ensure_msvcp120_std_streams();
  static const trt_named_fn k_msvcp120_fns[] = {
      // 1. basic_ios::basic_ios(void)
      {"??0?$basic_ios@DU?$char_traits@D@std@@@std@@IAE@XZ", (void*)&msvcp_basic_ios_ctor},
      {"??0?$basic_ios@DU?$char_traits@D@std@@@std@@IEAA@XZ", (void*)&msvcp_basic_ios_ctor},
      // 2. codecvt<wchar_t,char,int>::codecvt(size_t)
      {"??0?$codecvt@_WDH@std@@QAE@I@Z", (void*)&msvcp120_codecvt_wchar_ctor},
      {"??0?$codecvt@_WDH@std@@QEAA@_K@Z", (void*)&msvcp120_codecvt_wchar_ctor},
      // 3. _Yarn<char>::operator=(const char*)
      {"??4?$_Yarn@D@std@@QAEAAV01@PBD@Z", (void*)&msvcp120_yarn_assign_cstr},
      {"??4?$_Yarn@D@std@@QEAAAEAV01@PEBD@Z", (void*)&msvcp120_yarn_assign_cstr},
      // 4. basic_istream::operator>>(float&)
      {"??5?$basic_istream@DU?$char_traits@D@std@@@std@@QAEAAV01@AAM@Z", (void*)&msvcp120_basic_istream_read_float},
      {"??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@AEAM@Z", (void*)&msvcp120_basic_istream_read_float},
      // 5. basic_istream::operator>>(double&)
      {"??5?$basic_istream@DU?$char_traits@D@std@@@std@@QAEAAV01@AAN@Z", (void*)&msvcp120_basic_istream_read_double},
      {"??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@AEAN@Z", (void*)&msvcp120_basic_istream_read_double},
      // 6. basic_ostream::operator<<(unsigned short)
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@G@Z", (void*)&msvcp120_basic_ostream_print_ushort},
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@G@Z", (void*)&msvcp120_basic_ostream_print_ushort},
      // 7. basic_ostream::operator<<(unsigned int)
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@I@Z", (void*)&msvcp120_basic_ostream_print_uint},
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@I@Z", (void*)&msvcp120_basic_ostream_print_uint},
      // 8. basic_ostream::operator<<(basic_ostream& (*)(basic_ostream&))
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@P6AAAV01@AAV01@@Z@Z", (void*)&msvcp120_basic_ostream_print_func_ostream},
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@P6AAEAV01@AEAV01@@Z@Z", (void*)&msvcp120_basic_ostream_print_func_ostream},
      // 9. basic_ostream::operator<<(bool)
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@_N@Z", (void*)&msvcp120_basic_ostream_print_bool},
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@_N@Z", (void*)&msvcp120_basic_ostream_print_bool},
      // 10-11. codecvt vtables (DATA exports)
      {"??_7?$codecvt@_WDH@std@@6B@", (void*)g_pe64_vtable_codecvt_wchar},
      {"??_7codecvt_base@std@@6B@", (void*)g_pe64_vtable_codecvt_base},
      // 12. basic_istream vbase destructor
      {"??_D?$basic_istream@DU?$char_traits@D@std@@@std@@QAEXXZ", (void*)&msvcp120_basic_istream_vbase_dtor},
      {"??_D?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAXXZ", (void*)&msvcp120_basic_istream_vbase_dtor},
      // 13. codecvt<wchar_t,char,int>::_Getcat (static __cdecl)
      {"?_Getcat@?$codecvt@_WDH@std@@SAIPAPBVfacet@locale@2@PBV42@@Z", (void*)&msvcp120_codecvt_wchar_getcat},
      {"?_Getcat@?$codecvt@_WDH@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", (void*)&msvcp120_codecvt_wchar_getcat},
      // 14. basic_istream::_Ipfx
      {"?_Ipfx@?$basic_istream@DU?$char_traits@D@std@@@std@@QAE_N_N@Z", (void*)&msvcp120_basic_istream_ipfx},
      {"?_Ipfx@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA_N_N@Z", (void*)&msvcp120_basic_istream_ipfx},
      // 15. locale::_Locimp::_Locimp_Addfac (static __cdecl)
      {"?_Locimp_Addfac@_Locimp@locale@std@@CAXPAV123@PAVfacet@23@I@Z", (void*)&msvcp120_locimp_addfac},
      {"?_Locimp_Addfac@_Locimp@locale@std@@CAXPEAV123@PEAVfacet@23@_K@Z", (void*)&msvcp120_locimp_addfac},
      // 16. locale::_Locimp::_New_Locimp (static __cdecl)
      {"?_New_Locimp@_Locimp@locale@std@@CAPAV123@ABV123@@Z", (void*)&msvcp120_locimp_new_copy},
      {"?_New_Locimp@_Locimp@locale@std@@CAPEAV123@AEBV123@@Z", (void*)&msvcp120_locimp_new_copy},
      // 17. basic_ostream::_Osfx
      {"?_Osfx@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEXXZ", (void*)&msvcp_basic_ostream_osfx},
      {"?_Osfx@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAXXZ", (void*)&msvcp_basic_ostream_osfx},
      // 18-19. std::cerr / std::cout (DATA exports)
      {"?cerr@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A", (void*)g_pe64_msvcp120_cerr_buf},
      {"?cout@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A", (void*)g_pe64_msvcp120_cout_buf},
      // 20. basic_ostream::flush
      {"?flush@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV12@XZ", (void*)&msvcp_basic_ostream_flush},
      {"?flush@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@XZ", (void*)&msvcp_basic_ostream_flush},
      // 21. basic_istream::get(void)
      {"?get@?$basic_istream@DU?$char_traits@D@std@@@std@@QAEHXZ", (void*)&msvcp120_basic_istream_get},
      {"?get@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAHXZ", (void*)&msvcp120_basic_istream_get},
      // 22. codecvt<wchar_t,char,int>::id (DATA export)
      {"?id@?$codecvt@_WDH@std@@2V0locale@2@A", (void*)&g_pe64_msvcp120_codecvt_wchar_id},
      // 23. codecvt<wchar_t,char,int>::in
      {"?in@?$codecvt@_WDH@std@@QBEHAAHPBD1AAPBDPA_W3AAPA_W@Z", (void*)&msvcp120_codecvt_wchar_in},
      {"?in@?$codecvt@_WDH@std@@QEBAHAEAHPEBD1AEAPEBDPEA_W3AEAPEA_W@Z", (void*)&msvcp120_codecvt_wchar_in},
      // 24. codecvt<wchar_t,char,int>::out
      {"?out@?$codecvt@_WDH@std@@QBEHAAHPB_W1AAPB_WPAD3AAPAD@Z", (void*)&msvcp120_codecvt_wchar_out},
      {"?out@?$codecvt@_WDH@std@@QEBAHAEAHPEB_W1AEAPEB_WPEAD3AEAPEAD@Z", (void*)&msvcp120_codecvt_wchar_out},
      // 25. basic_streambuf::overflow
      {"?overflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHH@Z", (void*)&msvcp_sb_overflow},
      {"?overflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAHH@Z", (void*)&msvcp_sb_overflow},
      // 26. basic_streambuf::pbackfail
      {"?pbackfail@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHH@Z", (void*)&msvcp_sb_pbackfail},
      {"?pbackfail@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAHH@Z", (void*)&msvcp_sb_pbackfail},
      // 27. basic_ostream::put
      {"?put@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV12@D@Z", (void*)&msvcp120_basic_ostream_put},
      {"?put@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@D@Z", (void*)&msvcp120_basic_ostream_put},
      // 28. basic_streambuf::sbumpc
      {"?sbumpc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHXZ", (void*)&msvcp120_sb_sbumpc},
      {"?sbumpc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ", (void*)&msvcp120_sb_sbumpc},
      // 29. basic_streambuf::seekoff (fpos<int>, 64-bit streamoff _J)
      {"?seekoff@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE?AV?$fpos@H@2@_JHH@Z", (void*)&msvcp_sb_seekoff},
      {"?seekoff@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA?AV?$fpos@H@2@_JHH@Z", (void*)&msvcp_sb_seekoff},
      // 30. basic_streambuf::seekpos (fpos<int>)
      {"?seekpos@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE?AV?$fpos@H@2@V32@H@Z", (void*)&msvcp_sb_seekpos},
      {"?seekpos@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA?AV?$fpos@H@2@V32@H@Z", (void*)&msvcp_sb_seekpos},
      // 31. basic_streambuf::sgetc
      {"?sgetc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHXZ", (void*)&msvcp120_sb_sgetc},
      {"?sgetc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ", (void*)&msvcp120_sb_sgetc},
      // 32. basic_streambuf::sgetn (64-bit streamsize _J)
      {"?sgetn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAE_JPAD_J@Z", (void*)&msvcp_sb_sgetn},
      {"?sgetn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAA_JPEAD_J@Z", (void*)&msvcp_sb_sgetn},
      // 33. basic_streambuf::snextc
      {"?snextc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHXZ", (void*)&msvcp_sb_snextc},
      {"?snextc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ", (void*)&msvcp_sb_snextc},
      // 34. basic_streambuf::sputc
      {"?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHD@Z", (void*)&msvcp_sb_sputc},
      {"?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHD@Z", (void*)&msvcp_sb_sputc},
      // 35. basic_streambuf::sputn (64-bit streamsize _J)
      {"?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAE_JPBD_J@Z", (void*)&msvcp_sb_sputn},
      {"?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAA_JPEBD_J@Z", (void*)&msvcp_sb_sputn},
      // 36. basic_ostream::tellp (fpos<int>)
      {"?tellp@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAE?AV?$fpos@H@2@XZ", (void*)&msvcp120_basic_ostream_tellp},
      {"?tellp@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAA?AV?$fpos@H@2@XZ", (void*)&msvcp120_basic_ostream_tellp},
      // 37. std::uncaught_exception (registered under msvcp120.dll; same impl as msvcp140/x86)
      {"?uncaught_exception@std@@YA_NXZ", (void*)&msvcp_uncaught_exception},
      // 38. basic_streambuf::underflow
      {"?underflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHXZ", (void*)&msvcp_sb_underflow},
      {"?underflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAHXZ", (void*)&msvcp_sb_underflow},
      // 39. basic_ios::widen(char)
      {"?widen@?$basic_ios@DU?$char_traits@D@std@@@std@@QBEDD@Z", (void*)&msvcp120_basic_ios_widen},
      {"?widen@?$basic_ios@DU?$char_traits@D@std@@@std@@QEBADD@Z", (void*)&msvcp120_basic_ios_widen},
      // 40-43. IEEE-754 float/double Infinity and NaN constants (DATA exports)
      {"_FInf", (void*)&g_msvcp120_finf},
      {"_FNan", (void*)&g_msvcp120_fnan},
      {"_Inf", (void*)&g_msvcp120_inf},
      {"_Nan", (void*)&g_msvcp120_nan},
      // Sweep #3: PE32 msvcp120.dll gaps (Shadow Warrior Classic Redux, Star Wars Battlefront 2 Classic 2005)
      {"?_Winerror_map@std@@YAPBDH@Z", (void*)&msvcp_winerror_map},
      {"?_Syserror_map@std@@YAPBDH@Z", (void*)&msvcp_syserror_map},
      {"?_Xbad_alloc@std@@YAXXZ", (void*)&msvcp_xbad_alloc},
      {"?_Orphan_all@_Container_base0@std@@QAEXXZ", (void*)&msvcp100_orphan_all},
      {"?_Swap_all@_Container_base0@std@@QAEXAAU12@@Z", (void*)&msvcp100_swap_all},
      {"??0id@locale@std@@QAE@I@Z", (void*)&msvcp120_locale_id_ctor},
      {"??0_Lockit@std@@QAE@H@Z", (void*)&msvcp_lockit_ctor},
  };
  const int n = (int)(sizeof(k_msvcp120_fns) / sizeof(k_msvcp120_fns[0]));
  trt_module_register("msvcp120.dll", TRT_ROUTE_SYSTEM, k_msvcp120_fns, n);
  return 0;
}

// Run 96 Outlast: msvcp100.dll had no module at all; OLGame named exactly
// these three. The throw helpers share the msvcp140 shape (log + throw);
// _Orphan_all on a _Container_base0 with no proxy (release containers) is
// a no-op by definition, and with a proxy there are no bridge-owned
// iterators to orphan -- the proxy pointer is left untouched either way.
// Run 377: VS2010 _BADOFF is streamsize (i64), endl is a free
// function; both were missing from the msvcp100 table (Batman).
static i64 g_msvcp100_badoff = -1;
static void* TRT_GUEST_ABI msvcp100_endl(void* os) {
  if (os) msvcp_basic_ostream_flush(os);
  return os;
}
extern "C" int trt_bridge_register_msvcp100(void) {
  static const trt_named_fn k_msvcp100_fns[] = {
      {"?_Xout_of_range@std@@YAXPEBD@Z", (void*)&msvcp_xout_of_range},
      {"?_Xlength_error@std@@YAXPEBD@Z", (void*)&msvcp_xlength_error},
      {"?_Orphan_all@_Container_base0@std@@QEAAXXZ", (void*)&msvcp100_orphan_all},
      // Sweep #3: PE32 msvcp100.dll exports (Charlie.Murder, Poker Night 2)
      {"?_Xout_of_range@std@@YAXPBD@Z", (void*)&msvcp_xout_of_range},
      {"?_Xlength_error@std@@YAXPBD@Z", (void*)&msvcp_xlength_error},
      {"?_Orphan_all@_Container_base0@std@@QAEXXZ", (void*)&msvcp100_orphan_all},
      {"??0_Container_base12@std@@QAE@XZ", (void*)&msvcp100_orphan_all},
      {"??1_Container_base12@std@@QAE@XZ", (void*)&msvcp100_orphan_all},
      {"?max@?$numeric_limits@I@std@@SAIXZ", (void*)&msvcp100_numeric_limits_uint_max},
      {"?max@?$numeric_limits@M@std@@SAMXZ", (void*)&msvcp100_numeric_limits_flt_max},
      {"?pbackfail@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHH@Z", (void*)&msvcp_sb_pbackfail},
      {"?showmanyc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE_JXZ", (void*)&msvcp_sb_showmanyc},
      {"?uflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHXZ", (void*)&msvcp_sb_uflow},
      {"?xsgetn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE_JPAD_J@Z", (void*)&msvcp_sb_xsgetn},
      {"?xsputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE_JPBD_J@Z", (void*)&msvcp_sb_xsputn},
      {"?seekoff@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE?AV?$fpos@H@2@_JHH@Z", (void*)&msvcp_sb_seekoff},
      {"?seekpos@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAE?AV?$fpos@H@2@V32@H@Z", (void*)&msvcp_sb_seekpos},
      {"?setbuf@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEPAV12@PAD_J@Z", (void*)&msvcp_sb_setbuf},
      {"?imbue@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEXABVlocale@2@@Z", (void*)&msvcp_sb_imbue},
      // Run 377: Batman Arkham Origins iostream set (31 names).
      {"??0?$basic_ios@DU?$char_traits@D@std@@@std@@IAE@XZ", (void*)&msvcp_basic_ios_ctor},
      {"??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z", (void*)&msvcp_basic_iostream_ctor},
      {"??0?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAE@XZ", (void*)&msvcp_sb_ctor},
      {"??1?$basic_ios@DU?$char_traits@D@std@@@std@@UAE@XZ", (void*)&msvcp_stream_dtor},
      {"??1?$basic_iostream@DU?$char_traits@D@std@@@std@@UAE@XZ", (void*)&msvcp_stream_dtor},
      {"??1?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAE@XZ", (void*)&msvcp_sb_dtor},
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@H@Z", (void*)&msvcp_basic_ostream_print_int},
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@I@Z", (void*)&msvcp_basic_ostream_print_int},
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@P6AAAV01@AAV01@@Z@Z", (void*)&msvcp_basic_ostream_flush},
      {"??_7?$basic_ios@DU?$char_traits@D@std@@@std@@6B@", (void*)g_pe64_vtable_ios},
      {"??_7ios_base@std@@6B@", (void*)g_pe64_vtable_ios_base},
      {"?_BADOFF@std@@3_JB", (void*)&g_msvcp100_badoff},
      {"?_Ios_base_dtor@ios_base@std@@CAXPAV12@@Z", (void*)&msvcp_ios_base_dtor_static},
      {"?_Lock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAEXXZ", (void*)&msvcp_sb_lock},
      {"?_Osfx@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEXXZ", (void*)&msvcp_basic_ostream_osfx},
      {"?_Pninc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEPADXZ", (void*)&msvcp_sb_pninc},
      {"?_Unlock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAEXXZ", (void*)&msvcp_sb_unlock},
      {"?endl@std@@YAAAV?$basic_ostream@DU?$char_traits@D@std@@@1@AAV21@@Z", (void*)&msvcp100_endl},
      {"?flush@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV12@XZ", (void*)&msvcp_basic_ostream_flush},
      {"?setg@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEXPAD00@Z", (void*)&msvcp_sb_setg},
      {"?setstate@?$basic_ios@DU?$char_traits@D@std@@@std@@QAEXH_N@Z", (void*)&msvcp_basic_ios_setstate},
      {"?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHD@Z", (void*)&msvcp_sb_sputc},
      {"?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAE_JPBD_J@Z", (void*)&msvcp_sb_sputn},
      {"?sync@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHXZ", (void*)&msvcp_sb_sync},
      {"?uncaught_exception@std@@YA_NXZ", (void*)&msvcp_uncaught_exception},
      // Run 404: Alan Wake's American Nightmare msvcp100.dll surface
      {"??_7?$basic_ostream@DU?$char_traits@D@std@@@std@@6B@", (void*)g_pe64_vtable_ostream},
      {"??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QAE@PAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z", (void*)&msvcp_basic_ostream_ctor},
      {"?_Decref@facet@locale@std@@QAEPAV123@XZ", (void*)&msvcp120_locale_facet_decref},
      {"?_Incref@facet@locale@std@@QAEXXZ", (void*)&msvcp120_locale_facet_incref},
      {"?_Getgloballocale@locale@std@@CAPAV_Locimp@12@XZ", (void*)&msvcp_locale_getgloballocale},
      {"?always_noconv@codecvt_base@std@@QBE_NXZ", (void*)&msvcp_codecvt_base_always_noconv},
      {"?_Getcat@?$codecvt@DDH@std@@SAIPAPBVfacet@locale@2@PBV42@@Z", (void*)&msvcp_codecvt_char_getcat},
      {"??1_Lockit@std@@QAE@XZ", (void*)&msvcp_lockit_dtor},
      {"?id@?$codecvt@DDH@std@@2V0locale@2@A", (void*)&g_pe64_msvcp140_codecvt_char_id},
      {"?_Fiopen@std@@YAPAU_iobuf@@PBDHH@Z", (void*)&msvcp__Fiopen},
      {"?in@?$codecvt@DDH@std@@QBEHAAHPBD1AAPBDPAD3AAPAD@Z", (void*)&msvcp_codecvt_in},
      {"?unshift@?$codecvt@DDH@std@@QBEHAAHPAD1AAPAD@Z", (void*)&msvcp_codecvt_char_unshift},
      {"?out@?$codecvt@DDH@std@@QBEHAAHPBD1AAPBDPAD3AAPAD@Z", (void*)&msvcp_codecvt_out},
      {"?_Init@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IAEXXZ", (void*)&msvcp_sb_init_empty},
      {"?getloc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QBE?AVlocale@2@XZ", (void*)&msvcp_sb_getloc},
      {"?clear@?$basic_ios@DU?$char_traits@D@std@@@std@@QAEXH_N@Z", (void*)&msvcp_basic_ios_clear},
  };
  trt_module_register("msvcp100.dll", TRT_ROUTE_SYSTEM, k_msvcp100_fns,
                      (int)(sizeof(k_msvcp100_fns) / sizeof(k_msvcp100_fns[0])));
  return 0;
}

// Sweep #3: msvcp80.dll (VS2005 C++ std::basic_string & std::allocator for Worms Crazy Golf v0.2.54.0
// and Tom Clancys Splinter Cell Conviction, 19 launches).
// MSVC80 basic_string<char> layout (28 bytes on x86, SSO buf[16]):
//   +0x00: allocator proxy/pad (4 bytes)
//   +0x04: union { char buf[16]; char* ptr; }
//   +0x14: u32 mysize
//   +0x18: u32 myres (>= 16 means heap-allocated ptr)
struct msvcp80_string_a {
  u32 pad;
  union {
    char buf[16];
    char* ptr;
  } bx;
  u32 mysize;
  u32 myres;
};
struct msvcp80_string_w {
  u32 pad;
  union {
    u16 buf[8];
    u16* ptr;
  } bx;
  u32 mysize;
  u32 myres;
};
static const u32 g_msvcp80_string_npos = 0xFFFFFFFFu;
static const char* msvcp80_str_ptr(const msvcp80_string_a* s) {
  return (s->myres >= 16u && s->bx.ptr) ? s->bx.ptr : s->bx.buf;
}
static void* TRT_GUEST_ABI msvcp80_str_ctor_cstr(msvcp80_string_a* self, const char* s) {
  if (!self) return nullptr;
  self->pad = 0;
  const size_t len = s ? strlen(s) : 0;
  if (len < 16u) {
    if (len) memcpy(self->bx.buf, s, len);
    self->bx.buf[len] = '\0';
    self->mysize = static_cast<u32>(len);
    self->myres = 15u;
  } else {
    char* p = static_cast<char*>(crt_malloc(len + 1));
    if (p) {
      memcpy(p, s, len + 1);
      self->bx.ptr = p;
      self->mysize = static_cast<u32>(len);
      self->myres = static_cast<u32>(len);
    } else {
      self->bx.buf[0] = '\0';
      self->mysize = 0;
      self->myres = 15u;
    }
  }
  return self;
}
static void* TRT_GUEST_ABI msvcp80_str_ctor_copy(msvcp80_string_a* self, const msvcp80_string_a* other) {
  return msvcp80_str_ctor_cstr(self, other ? msvcp80_str_ptr(other) : "");
}
static void TRT_GUEST_ABI msvcp80_str_dtor(msvcp80_string_a* self) {
  if (!self) return;
  if (self->myres >= 16u && self->bx.ptr) {
    crt_free(self->bx.ptr);
    self->bx.ptr = nullptr;
  }
  self->mysize = 0;
  self->myres = 15u;
}
static const char* TRT_GUEST_ABI msvcp80_str_c_str(const msvcp80_string_a* self) {
  return self ? msvcp80_str_ptr(self) : "";
}
static void* TRT_GUEST_ABI msvcp80_str_substr(const msvcp80_string_a* self, msvcp80_string_a* out,
    u32 off, u32 count) {
  if (!out) return nullptr;
  if (!self) return msvcp80_str_ctor_cstr(out, "");
  const u32 sz = self->mysize;
  if (off >= sz) return msvcp80_str_ctor_cstr(out, "");
  const u32 avail = sz - off;
  const u32 n = (count < avail) ? count : avail;
  const char* src = msvcp80_str_ptr(self) + off;
  out->pad = 0;
  if (n < 16u) {
    if (n) memcpy(out->bx.buf, src, n);
    out->bx.buf[n] = '\0';
    out->mysize = n;
    out->myres = 15u;
  } else {
    char* p = static_cast<char*>(crt_malloc(n + 1));
    if (p) {
      memcpy(p, src, n);
      p[n] = '\0';
      out->bx.ptr = p;
      out->mysize = n;
      out->myres = n;
    } else {
      out->bx.buf[0] = '\0';
      out->mysize = 0;
      out->myres = 15u;
    }
  }
  return out;
}
static void* TRT_GUEST_ABI msvcp80_wstr_ctor(msvcp80_string_w* self) {
  if (!self) return nullptr;
  self->pad = 0;
  self->bx.buf[0] = 0;
  self->mysize = 0;
  self->myres = 7u;
  return self;
}
static void TRT_GUEST_ABI msvcp80_wstr_dtor(msvcp80_string_w* self) {
  if (!self) return;
  if (self->myres >= 8u && self->bx.ptr) {
    crt_free(self->bx.ptr);
    self->bx.ptr = nullptr;
  }
  self->mysize = 0;
  self->myres = 7u;
}
static void TRT_GUEST_ABI msvcp80_wstr_resize(msvcp80_string_w* self, u32 new_size) {
  if (!self) return;
  if (new_size <= self->myres) {
    u16* dst = (self->myres >= 8u && self->bx.ptr) ? self->bx.ptr : self->bx.buf;
    if (new_size > self->mysize) {
      memset(dst + self->mysize, 0, (new_size - self->mysize) * sizeof(u16));
    }
    dst[new_size] = 0;
    self->mysize = new_size;
    return;
  }
  u16* p = static_cast<u16*>(crt_malloc((static_cast<u64>(new_size) + 1u) * sizeof(u16)));
  if (!p) return;
  const u16* old = (self->myres >= 8u && self->bx.ptr) ? self->bx.ptr : self->bx.buf;
  if (self->mysize) memcpy(p, old, self->mysize * sizeof(u16));
  memset(p + self->mysize, 0, (new_size - self->mysize + 1u) * sizeof(u16));
  if (self->myres >= 8u && self->bx.ptr) crt_free(self->bx.ptr);
  self->bx.ptr = p;
  self->mysize = new_size;
  self->myres = new_size;
}
static void* TRT_GUEST_ABI msvcp80_alloc_ctor_copy(void* self, const void* other) {
  (void)other;
  return self;
}
static u32 TRT_GUEST_ABI msvcp80_alloc_max_size(const void* self) {
  (void)self;
  return 0x7FFFFFFFu;
}
static void* TRT_GUEST_ABI msvcp80_alloc_allocate(void* self, u32 count) {
  (void)self;
  return crt_malloc(count ? count : 1u);
}
static void TRT_GUEST_ABI msvcp80_alloc_deallocate(void* self, void* ptr, u32 count) {
  (void)self; (void)count;
  crt_free(ptr);
}

// Run 422: the rest of the GHWT_Definitive MSVCP80 import set (48 names).
// The host structs above keep the VS2005 layout (pad at +0, _Bx at +4), so
// these are real copies/searches over that storage, not stubs. Stream and
// ios objects have no host-side state by precedent (the msvcp100 host table
// keeps none either): those names live in the PE32 trap lane only.
static const u32 g_msvcp80_wstring_npos = 0xFFFFFFFFu;
static char* msvcp80_str_data(msvcp80_string_a* s) {
  return (s->myres >= 16u && s->bx.ptr) ? s->bx.ptr : s->bx.buf;
}
static void msvcp80_str_set(msvcp80_string_a* s, const char* src, u32 len) {
  if (!s) return;
  char* old = (s->myres >= 16u) ? s->bx.ptr : nullptr;
  s->pad = 0;
  if (len < 16u) {
    if (len && src) memcpy(s->bx.buf, src, len);
    s->bx.buf[len] = '\0';
    s->mysize = len;
    s->myres = 15u;
    if (old) crt_free(old);
    return;
  }
  char* p = static_cast<char*>(crt_malloc(len + 1u));
  if (!p) {
    s->bx.buf[0] = '\0';
    s->mysize = 0;
    s->myres = 15u;
    return;
  }
  if (src) memcpy(p, src, len);
  p[len] = '\0';
  s->bx.ptr = p;
  s->mysize = len;
  s->myres = len;
  if (old && old != p) crt_free(old);
}
static u16* msvcp80_wstr_data(msvcp80_string_w* s) {
  return (s->myres >= 8u && s->bx.ptr) ? s->bx.ptr : s->bx.buf;
}
static void msvcp80_wstr_set(msvcp80_string_w* s, const u16* src, u32 len) {
  if (!s) return;
  u16* old = (s->myres >= 8u) ? s->bx.ptr : nullptr;
  s->pad = 0;
  if (len < 8u) {
    if (len && src) memcpy(s->bx.buf, src, len * sizeof(u16));
    s->bx.buf[len] = 0;
    s->mysize = len;
    s->myres = 7u;
    if (old) crt_free(old);
    return;
  }
  u16* p = static_cast<u16*>(crt_malloc((static_cast<u64>(len) + 1u) * sizeof(u16)));
  if (!p) {
    s->bx.buf[0] = 0;
    s->mysize = 0;
    s->myres = 7u;
    return;
  }
  if (src) memcpy(p, src, len * sizeof(u16));
  p[len] = 0;
  s->bx.ptr = p;
  s->mysize = len;
  s->myres = len;
  if (old && old != p) crt_free(old);
}
static void* TRT_GUEST_ABI msvcp80_str_ctor_default(msvcp80_string_a* self) {
  if (!self) return nullptr;
  self->pad = 0;
  self->bx.buf[0] = '\0';
  self->mysize = 0;
  self->myres = 15u;
  return self;
}
static void* TRT_GUEST_ABI msvcp80_str_assign_str(msvcp80_string_a* self,
                                                  const msvcp80_string_a* other) {
  if (!self) return nullptr;
  if (other && other != self)
    msvcp80_str_set(self, msvcp80_str_ptr(other), other->mysize);
  return self;
}
static void* TRT_GUEST_ABI msvcp80_str_assign_cstr(msvcp80_string_a* self,
                                                   const char* src) {
  if (!self) return nullptr;
  msvcp80_str_set(self, src ? src : "", src ? (u32)strlen(src) : 0u);
  return self;
}
static void* TRT_GUEST_ABI msvcp80_str_append_cstr(msvcp80_string_a* self,
                                                   const char* src) {
  if (!self) return nullptr;
  const u32 a = self->mysize;
  const u32 b = src ? (u32)strlen(src) : 0u;
  if (!b) return self;
  char* tmp = static_cast<char*>(crt_malloc(a + b + 1u));
  if (!tmp) return self;
  if (a) memcpy(tmp, msvcp80_str_ptr(self), a);
  memcpy(tmp + a, src, b);
  tmp[a + b] = '\0';
  msvcp80_str_set(self, tmp, a + b);
  crt_free(tmp);
  return self;
}
static void* TRT_GUEST_ABI msvcp80_str_append_str(msvcp80_string_a* self,
                                                  const msvcp80_string_a* other) {
  return msvcp80_str_append_cstr(self, other ? msvcp80_str_ptr(other) : nullptr);
}
static void* TRT_GUEST_ABI msvcp80_str_plus_char(msvcp80_string_a* self, int c) {
  if (!self) return nullptr;
  const char ch = static_cast<char>(c);
  const u32 a = self->mysize;
  char* tmp = static_cast<char*>(crt_malloc(a + 2u));
  if (!tmp) return self;
  if (a) memcpy(tmp, msvcp80_str_ptr(self), a);
  tmp[a] = ch;
  tmp[a + 1] = '\0';
  msvcp80_str_set(self, tmp, a + 1u);
  crt_free(tmp);
  return self;
}
static char* TRT_GUEST_ABI msvcp80_str_at(msvcp80_string_a* self, u32 index) {
  if (!self || index > self->mysize) return nullptr;
  return msvcp80_str_data(self) + index;
}
static u32 TRT_GUEST_ABI msvcp80_str_size(const msvcp80_string_a* self) {
  return self ? self->mysize : 0u;
}
// std::string::find returns npos when pos > size(); an empty needle at a
// valid pos matches at pos.
static u32 msvcp80_find_impl(const char* hay, u32 hlen, const char* needle,
                             u32 nlen, u32 pos) {
  if (pos > hlen) return 0xFFFFFFFFu;
  if (!nlen) return pos;
  for (u32 i = pos; i + nlen <= hlen; ++i) {
    if (memcmp(hay + i, needle, nlen) == 0) return i;
  }
  return 0xFFFFFFFFu;
}
static u32 TRT_GUEST_ABI msvcp80_str_find_str(const msvcp80_string_a* self,
                                              const msvcp80_string_a* needle,
                                              u32 pos) {
  if (!self) return 0xFFFFFFFFu;
  return msvcp80_find_impl(msvcp80_str_ptr(self), self->mysize,
                           needle ? msvcp80_str_ptr(needle) : "",
                           needle ? needle->mysize : 0u, pos);
}
static u32 TRT_GUEST_ABI msvcp80_str_find_cstr(const msvcp80_string_a* self,
                                               const char* needle, u32 pos) {
  if (!self) return 0xFFFFFFFFu;
  return msvcp80_find_impl(msvcp80_str_ptr(self), self->mysize,
                           needle ? needle : "",
                           needle ? (u32)strlen(needle) : 0u, pos);
}
static u32 TRT_GUEST_ABI msvcp80_str_rfind_char(const msvcp80_string_a* self,
                                                int c, u32 pos) {
  if (!self || !self->mysize) return 0xFFFFFFFFu;
  const char* d = msvcp80_str_ptr(self);
  u32 i = pos < self->mysize ? pos : self->mysize - 1u;
  for (;;) {
    if (d[i] == static_cast<char>(c)) return i;
    if (i == 0) return 0xFFFFFFFFu;
    --i;
  }
}
static void TRT_GUEST_ABI msvcp80_str_resize(msvcp80_string_a* self, u32 n) {
  if (!self) return;
  const u32 old = self->mysize;
  if (n <= old) {
    char* d = msvcp80_str_data(self);
    d[n] = '\0';
    self->mysize = n;
    return;
  }
  char* tmp = static_cast<char*>(crt_malloc(n + 1u));
  if (!tmp) return;
  if (old) memcpy(tmp, msvcp80_str_ptr(self), old);
  memset(tmp + old, 0, n - old);
  tmp[n] = '\0';
  msvcp80_str_set(self, tmp, n);
  crt_free(tmp);
}
static void TRT_GUEST_ABI msvcp80_str_swap(msvcp80_string_a* self,
                                          msvcp80_string_a* other) {
  if (!self || !other || self == other) return;
  alignas(8) msvcp80_string_a tmp{};
  memcpy(&tmp, self, sizeof(tmp));
  memcpy(self, other, sizeof(tmp));
  memcpy(other, &tmp, sizeof(tmp));
}
static void* TRT_GUEST_ABI msvcp80_str_erase(msvcp80_string_a* self, u32 off,
                                             u32 count) {
  if (!self) return nullptr;
  if (off >= self->mysize) return self;
  const u32 avail = self->mysize - off;
  const u32 n = count < avail ? count : avail;
  if (!n) return self;
  char* tmp = static_cast<char*>(crt_malloc(self->mysize - n + 1u));
  if (!tmp) return self;
  const char* d = msvcp80_str_ptr(self);
  if (off) memcpy(tmp, d, off);
  memcpy(tmp + off, d + off + n, self->mysize - off - n);
  tmp[self->mysize - n] = '\0';
  msvcp80_str_set(self, tmp, self->mysize - n);
  crt_free(tmp);
  return self;
}
static int TRT_GUEST_ABI msvcp80_str_eq(const msvcp80_string_a* a,
                                        const msvcp80_string_a* b) {
  if (!a || !b) return a == b ? 1 : 0;
  if (a->mysize != b->mysize) return 0;
  return memcmp(msvcp80_str_ptr(a), msvcp80_str_ptr(b), a->mysize) == 0 ? 1 : 0;
}
static int TRT_GUEST_ABI msvcp80_str_lt(const msvcp80_string_a* a,
                                        const msvcp80_string_a* b) {
  if (!a || !b) return 0;
  const u32 n = a->mysize < b->mysize ? a->mysize : b->mysize;
  const int c = n ? memcmp(msvcp80_str_ptr(a), msvcp80_str_ptr(b), n) : 0;
  if (c != 0) return c < 0 ? 1 : 0;
  return a->mysize < b->mysize ? 1 : 0;
}
static u32 TRT_GUEST_ABI msvcp80_char_traits_length(const char* s) {
  return s ? (u32)strlen(s) : 0u;
}
static int TRT_GUEST_ABI msvcp80_char_traits_eof(void) {
  return -1;  // char_traits<char>::eof() == EOF
}

// basic_string<wchar_t> (same layout, 2-byte elements, 7-element SSO)
static void* TRT_GUEST_ABI msvcp80_wstr_ctor_cstr(msvcp80_string_w* self,
                                                  const u16* src) {
  if (!self) return nullptr;
  u32 len = 0;
  if (src) while (src[len]) ++len;
  msvcp80_wstr_set(self, src, len);
  return self;
}
static void* TRT_GUEST_ABI msvcp80_wstr_ctor_copy(msvcp80_string_w* self,
                                                  const msvcp80_string_w* other) {
  if (!self) return nullptr;
  if (!other) return msvcp80_wstr_ctor_cstr(self, nullptr);
  const u16* d = (other->myres >= 8u && other->bx.ptr) ? other->bx.ptr
                                                      : other->bx.buf;
  msvcp80_wstr_set(self, d, other->mysize);
  return self;
}
static void* TRT_GUEST_ABI msvcp80_wstr_assign_str(msvcp80_string_w* self,
                                                  const msvcp80_string_w* other) {
  if (!self) return nullptr;
  if (other && other != self) {
    const u16* d = (other->myres >= 8u && other->bx.ptr) ? other->bx.ptr
                                                        : other->bx.buf;
    msvcp80_wstr_set(self, d, other->mysize);
  }
  return self;
}
static u16* TRT_GUEST_ABI msvcp80_wstr_myptr(msvcp80_string_w* self) {
  return self ? msvcp80_wstr_data(self) : nullptr;
}
static void TRT_GUEST_ABI msvcp80_wstr_swap(msvcp80_string_w* self,
                                           msvcp80_string_w* other) {
  if (!self || !other || self == other) return;
  alignas(8) msvcp80_string_w tmp{};
  memcpy(&tmp, self, sizeof(tmp));
  memcpy(self, other, sizeof(tmp));
  memcpy(other, &tmp, sizeof(tmp));
}
static int TRT_GUEST_ABI msvcp80_wstr_eq(const msvcp80_string_w* a,
                                         const msvcp80_string_w* b) {
  if (!a || !b) return a == b ? 1 : 0;
  if (a->mysize != b->mysize) return 0;
  const u16* da = (a->myres >= 8u && a->bx.ptr) ? a->bx.ptr : a->bx.buf;
  const u16* db = (b->myres >= 8u && b->bx.ptr) ? b->bx.ptr : b->bx.buf;
  return memcmp(da, db, a->mysize * sizeof(u16)) == 0 ? 1 : 0;
}
static u32 msvcp80_wfind_impl(const u16* hay, u32 hlen, const u16* needle,
                              u32 nlen, u32 pos) {
  if (pos > hlen) return 0xFFFFFFFFu;
  if (!nlen) return pos;
  for (u32 i = pos; i + nlen <= hlen; ++i) {
    if (memcmp(hay + i, needle, nlen * sizeof(u16)) == 0) return i;
  }
  return 0xFFFFFFFFu;
}
static u32 TRT_GUEST_ABI msvcp80_wstr_find_str(const msvcp80_string_w* self,
                                               const msvcp80_string_w* needle,
                                               u32 pos) {
  if (!self) return 0xFFFFFFFFu;
  const u16* d = (self->myres >= 8u && self->bx.ptr) ? self->bx.ptr
                                                     : self->bx.buf;
  const u16* n = needle ? ((needle->myres >= 8u && needle->bx.ptr)
                               ? needle->bx.ptr : needle->bx.buf) : nullptr;
  return msvcp80_wfind_impl(d, self->mysize, n, needle ? needle->mysize : 0u,
                            pos);
}
static u32 TRT_GUEST_ABI msvcp80_wstr_find_cstr(const msvcp80_string_w* self,
                                                const u16* needle, u32 pos) {
  if (!self) return 0xFFFFFFFFu;
  u32 nlen = 0;
  if (needle) while (needle[nlen]) ++nlen;
  const u16* d = (self->myres >= 8u && self->bx.ptr) ? self->bx.ptr
                                                     : self->bx.buf;
  return msvcp80_wfind_impl(d, self->mysize, needle, nlen, pos);
}
static void* TRT_GUEST_ABI msvcp80_wstr_erase(msvcp80_string_w* self, u32 off,
                                              u32 count) {
  if (!self || off >= self->mysize) return self;
  const u32 avail = self->mysize - off;
  const u32 n = count < avail ? count : avail;
  if (!n) return self;
  u16* d = msvcp80_wstr_data(self);
  memmove(d + off, d + off + n, (self->mysize - off - n) * sizeof(u16));
  self->mysize -= n;
  d[self->mysize] = 0;
  return self;
}
static void* TRT_GUEST_ABI msvcp80_wstr_substr(const msvcp80_string_w* self,
                                               msvcp80_string_w* out, u32 off,
                                               u32 count) {
  if (!out) return nullptr;
  const u32 sz = self ? self->mysize : 0u;
  if (!self || off >= sz) return msvcp80_wstr_ctor_cstr(out, nullptr);
  const u32 avail = sz - off;
  const u32 n = count < avail ? count : avail;
  const u16* d = (self->myres >= 8u && self->bx.ptr) ? self->bx.ptr
                                                     : self->bx.buf;
  msvcp80_wstr_set(out, d + off, n);
  return out;
}
static u16* TRT_GUEST_ABI msvcp80_wstr_begin(msvcp80_string_w* self) {
  return self ? msvcp80_wstr_data(self) : nullptr;
}
static u16* TRT_GUEST_ABI msvcp80_wstr_end(msvcp80_string_w* self) {
  return self ? msvcp80_wstr_data(self) + self->mysize : nullptr;
}
extern "C" int trt_bridge_register_msvcp80(void) {
  static const trt_named_fn k_msvcp80_fns[] = {
      {"??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@PBD@Z", (void*)&msvcp80_str_ctor_cstr},
      {"??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@ABV01@@Z", (void*)&msvcp80_str_ctor_copy},
      {"??1?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@XZ", (void*)&msvcp80_str_dtor},
      {"?c_str@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEPBDXZ", (void*)&msvcp80_str_c_str},
      {"?substr@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBE?AV12@II@Z", (void*)&msvcp80_str_substr},
      {"?npos@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@2IB", (void*)&g_msvcp80_string_npos},
      {"??0?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE@XZ", (void*)&msvcp80_wstr_ctor},
      {"??1?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE@XZ", (void*)&msvcp80_wstr_dtor},
      {"?resize@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAEXI@Z", (void*)&msvcp80_wstr_resize},
      {"??0?$allocator@D@std@@QAE@ABV01@@Z", (void*)&msvcp80_alloc_ctor_copy},
      {"?max_size@?$allocator@D@std@@QBEIXZ", (void*)&msvcp80_alloc_max_size},
      {"?allocate@?$allocator@D@std@@QAEPADI@Z", (void*)&msvcp80_alloc_allocate},
      {"?deallocate@?$allocator@D@std@@QAEXPADI@Z", (void*)&msvcp80_alloc_deallocate},
      // Run 422: GHWT_Definitive basic_string<char/wchar_t> surface. Only
      // the string/allocator half has a host-side implementation; the
      // stream, ios_base and istream/ostream names stay in the x86 lane
      // (no host-side stream state exists by msvcp100 precedent).
      {"??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@XZ", (void*)&msvcp80_str_ctor_default},
      {"??4?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV01@ABV01@@Z", (void*)&msvcp80_str_assign_str},
      {"??4?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV01@PBD@Z", (void*)&msvcp80_str_assign_cstr},
      {"?append@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@PBD@Z", (void*)&msvcp80_str_append_cstr},
      {"?append@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@ABV12@@Z", (void*)&msvcp80_str_append_str},
      {"??Y?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV01@D@Z", (void*)&msvcp80_str_plus_char},
      {"??Y?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV01@PBD@Z", (void*)&msvcp80_str_append_cstr},
      {"??A?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEABDI@Z", (void*)&msvcp80_str_at},
      {"??A?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAADI@Z", (void*)&msvcp80_str_at},
      {"?size@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIXZ", (void*)&msvcp80_str_size},
      {"?find@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIABV12@I@Z", (void*)&msvcp80_str_find_str},
      {"?find@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIPBDI@Z", (void*)&msvcp80_str_find_cstr},
      {"?rfind@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIDI@Z", (void*)&msvcp80_str_rfind_char},
      {"?resize@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEXI@Z", (void*)&msvcp80_str_resize},
      {"?swap@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEXAAV12@@Z", (void*)&msvcp80_str_swap},
      {"?erase@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@II@Z", (void*)&msvcp80_str_erase},
      {"??$?8DU?$char_traits@D@std@@V?$allocator@D@1@@std@@YA_NABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@1@@0@0@Z", (void*)&msvcp80_str_eq},
      {"??$?MDU?$char_traits@D@std@@V?$allocator@D@1@@std@@YA_NABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@1@@0@0@Z", (void*)&msvcp80_str_lt},
      {"?length@?$char_traits@D@std@@SAIPBD@Z", (void*)&msvcp80_char_traits_length},
      {"?eof@?$char_traits@D@std@@SAHXZ", (void*)&msvcp80_char_traits_eof},
      {"??0?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE@PB_W@Z", (void*)&msvcp80_wstr_ctor_cstr},
      {"??0?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE@ABV01@@Z", (void*)&msvcp80_wstr_ctor_copy},
      {"??4?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAEAAV01@ABV01@@Z", (void*)&msvcp80_wstr_assign_str},
      {"?_Myptr@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@IAEPA_WXZ", (void*)&msvcp80_wstr_myptr},
      {"?swap@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAEXAAV12@@Z", (void*)&msvcp80_wstr_swap},
      {"??$?8_WU?$char_traits@_W@std@@V?$allocator@_W@1@@std@@YA_NABV?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@1@@0@0@Z", (void*)&msvcp80_wstr_eq},
      {"?find@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QBEIABV12@I@Z", (void*)&msvcp80_wstr_find_str},
      {"?find@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QBEIPB_WI@Z", (void*)&msvcp80_wstr_find_cstr},
      {"?erase@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAEAAV12@II@Z", (void*)&msvcp80_wstr_erase},
      {"?substr@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QBE?AV12@II@Z", (void*)&msvcp80_wstr_substr},
      {"?npos@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@2IB", (void*)&g_msvcp80_wstring_npos},
      {"?begin@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE?AV?$_String_iterator@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@2@XZ", (void*)&msvcp80_wstr_begin},
      {"?end@?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE?AV?$_String_iterator@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@2@XZ", (void*)&msvcp80_wstr_end},
  };
  trt_module_register("msvcp80.dll", TRT_ROUTE_SYSTEM, k_msvcp80_fns,
                      (int)(sizeof(k_msvcp80_fns) / sizeof(k_msvcp80_fns[0])));
  return 0;
}

// Run 417: msvcp60.dll (VC6) had NO module at all. Syberia imports 17
// std::basic_string<char> names. VC6 layout differs from VS2005+: no SSO,
// heap buffer with a refcount byte at _Ptr[-1] (255 = frozen/owned), empty
// string points at the static _Nullstr buffer. The x86 guest layout
// (_Alval pad +0, _Ptr +4, _Len +8, _Res +12; 16 bytes) is implemented in
// the PE32 trap lane (x86_bridge.cpp); this host table mirrors the same
// semantics with host pointers for resolve/conformance and tests.
struct msvcp60_string {
  void* alval;
  char* ptr;
  u32 len;
  u32 res;
};
static char g_msvcp60_nullstr_c[2] = {(char)255, 0};
static const u32 g_msvcp60_string_npos = 0xFFFFFFFFu;
static char* msvcp60_nullstr() { return g_msvcp60_nullstr_c + 1; }
static bool msvcp60_owned(const msvcp60_string* s) {
  return s->ptr && s->ptr != msvcp60_nullstr() &&
         (unsigned char)s->ptr[-1] == 255;
}
static void msvcp60_set(msvcp60_string* s, const char* src, u32 len) {
  if (msvcp60_owned(s)) crt_free(s->ptr - 1);
  s->alval = nullptr;
  if (!len) {
    s->ptr = msvcp60_nullstr(); s->len = 0; s->res = 0;
    return;
  }
  char* base = static_cast<char*>(crt_malloc(len + 2u));
  if (!base) { s->ptr = msvcp60_nullstr(); s->len = 0; s->res = 0; return; }
  base[0] = (char)255;
  if (src) memcpy(base + 1, src, len);
  base[1 + len] = '\0';
  s->ptr = base + 1; s->len = len; s->res = len;
}
static void* TRT_GUEST_ABI msvcp60_str_ctor_default(msvcp60_string* s) {
  if (!s) return nullptr;
  s->alval = nullptr; s->ptr = msvcp60_nullstr(); s->len = 0; s->res = 0;
  return s;
}
static void* TRT_GUEST_ABI msvcp60_str_ctor_cstr(msvcp60_string* s,
    const char* src, const void* alloc) {
  (void)alloc;
  if (!s) return nullptr;
  s->ptr = nullptr;
  msvcp60_set(s, src, src ? (u32)strlen(src) : 0u);
  return s;
}
static void* TRT_GUEST_ABI msvcp60_str_ctor_copy(msvcp60_string* s,
    const msvcp60_string* other) {
  if (!s) return nullptr;
  s->ptr = nullptr;
  msvcp60_set(s, other ? other->ptr : nullptr, other ? other->len : 0u);
  return s;
}
static void TRT_GUEST_ABI msvcp60_str_tidy(msvcp60_string* s, int /*trim*/) {
  if (!s) return;
  if (msvcp60_owned(s)) crt_free(s->ptr - 1);
  s->ptr = msvcp60_nullstr(); s->len = 0; s->res = 0;
}
static void TRT_GUEST_ABI msvcp60_str_dtor(msvcp60_string* s) {
  msvcp60_str_tidy(s, 0);
}
static void* TRT_GUEST_ABI msvcp60_str_assign_ptr(msvcp60_string* s,
    const char* src, u32 len) {
  if (!s) return nullptr;
  if (src && s->ptr && src >= s->ptr && src < s->ptr + s->len + 1u) {
    char* tmp = static_cast<char*>(crt_malloc(len + 1u));
    if (tmp) { memcpy(tmp, src, len); tmp[len] = '\0';
               msvcp60_set(s, tmp, len); crt_free(tmp); return s; }
  }
  msvcp60_set(s, src, len);
  return s;
}
static void* TRT_GUEST_ABI msvcp60_str_assign_str(msvcp60_string* s,
    const msvcp60_string* other, u32 pos, u32 count) {
  if (!s) return nullptr;
  if (!other || pos >= other->len) return msvcp60_str_assign_ptr(s, nullptr, 0);
  const u32 avail = other->len - pos;
  return msvcp60_str_assign_ptr(s, other->ptr + pos,
                                count < avail ? count : avail);
}
static void* TRT_GUEST_ABI msvcp60_str_append_count(msvcp60_string* s,
    u32 count, int ch) {
  if (!s) return nullptr;
  const u32 old = s->len;
  char* tmp = static_cast<char*>(crt_malloc(old + count + 1u));
  if (!tmp) return s;
  if (old) memcpy(tmp, s->ptr, old);
  memset(tmp + old, ch, count);
  tmp[old + count] = '\0';
  msvcp60_set(s, tmp, old + count);
  crt_free(tmp);
  return s;
}
static void* TRT_GUEST_ABI msvcp60_str_erase(msvcp60_string* s, u32 pos, u32 count) {
  if (!s) return nullptr;
  if (pos < s->len) {
    const u32 avail = s->len - pos;
    const u32 n = count < avail ? count : avail;
    char* tmp = static_cast<char*>(crt_malloc(s->len - n + 1u));
    if (tmp) {
      memcpy(tmp, s->ptr, pos);
      memcpy(tmp + pos, s->ptr + pos + n, s->len - pos - n);
      tmp[s->len - n] = '\0';
      msvcp60_set(s, tmp, s->len - n);
      crt_free(tmp);
    }
  }
  return s;
}
static void TRT_GUEST_ABI msvcp60_str_eos(msvcp60_string* s, u32 len) {
  if (!s || !s->ptr) return;
  if (len > s->res) len = s->res;
  s->len = len;
  s->ptr[len] = '\0';
}
static void TRT_GUEST_ABI msvcp60_str_freeze(msvcp60_string* s) {
  if (s && s->ptr && s->ptr != msvcp60_nullstr())
    s->ptr[-1] = (char)255;
}
static void TRT_GUEST_ABI msvcp60_str_copy(msvcp60_string* s, u32 /*len*/) {
  if (!s || !s->ptr || s->ptr == msvcp60_nullstr()) return;
  if ((unsigned char)s->ptr[-1] != 255) {
    const u32 len = s->len;
    char* base = static_cast<char*>(crt_malloc(len + 2u));
    if (!base) return;
    base[0] = (char)255;
    memcpy(base + 1, s->ptr, len + 1u);
    s->ptr = base + 1;
  }
}
static unsigned char* TRT_GUEST_ABI msvcp60_str_refcnt(msvcp60_string* s,
    const char* ptr) {
  (void)s;
  return ptr ? (unsigned char*)(ptr - 1) : nullptr;
}
static int TRT_GUEST_ABI msvcp60_str_grow(msvcp60_string* s, u32 n, int trim) {
  if (!s) return 0;
  if (n <= s->res && !trim) return 0;
  if (n < s->len) n = s->len;
  if (n == s->res) return 0;
  char* base = static_cast<char*>(crt_malloc(n + 2u));
  if (!base) return 0;
  base[0] = (char)255;
  if (s->len) memcpy(base + 1, s->ptr, s->len);
  base[1 + s->len] = '\0';
  if (msvcp60_owned(s)) crt_free(s->ptr - 1);
  s->ptr = base + 1; s->res = n;
  return 1;
}
static u32 TRT_GUEST_ABI msvcp60_str_max_size(const msvcp60_string* s) {
  (void)s;
  return 0x7FFFFFFFu;
}
static const char* TRT_GUEST_ABI msvcp60_str_c_str(const msvcp60_string* s) {
  return (s && s->ptr) ? s->ptr : "";
}
static u32 TRT_GUEST_ABI msvcp60_str_size(const msvcp60_string* s) {
  return s ? s->len : 0u;
}
static int TRT_GUEST_ABI msvcp60_str_eq_cstr(const msvcp60_string* s,
    const char* cstr) {
  if (!s || !s->ptr || !cstr) return 0;
  return s->len == strlen(cstr) && memcmp(s->ptr, cstr, s->len) == 0;
}
static void TRT_GUEST_ABI msvcp60_xran() { crt_abort(); }
static void TRT_GUEST_ABI msvcp60_xlen() { crt_abort(); }
extern "C" int trt_bridge_register_msvcp60(void) {
  static const trt_named_fn k_msvcp60_fns[] = {
      {"??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@XZ", (void*)&msvcp60_str_ctor_default},
      {"??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@PBDABV?$allocator@D@2@@Z", (void*)&msvcp60_str_ctor_cstr},
      {"??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@ABV01@@Z", (void*)&msvcp60_str_ctor_copy},
      {"??1?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@XZ", (void*)&msvcp60_str_dtor},
      {"?assign@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@ABV12@II@Z", (void*)&msvcp60_str_assign_str},
      {"?assign@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@PBDI@Z", (void*)&msvcp60_str_assign_ptr},
      {"?append@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@ID@Z", (void*)&msvcp60_str_append_count},
      {"?erase@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@II@Z", (void*)&msvcp60_str_erase},
      {"?_Eos@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@AAEXI@Z", (void*)&msvcp60_str_eos},
      {"?_Freeze@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@AAEXXZ", (void*)&msvcp60_str_freeze},
      {"?_Copy@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@AAEXI@Z", (void*)&msvcp60_str_copy},
      {"?_Refcnt@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@AAEAAEPBD@Z", (void*)&msvcp60_str_refcnt},
      {"?_Grow@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@AAE_NI_N@Z", (void*)&msvcp60_str_grow},
      {"?_Tidy@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@AAEX_N@Z", (void*)&msvcp60_str_tidy},
      {"?max_size@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIXZ", (void*)&msvcp60_str_max_size},
      {"?c_str@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEPBDXZ", (void*)&msvcp60_str_c_str},
      {"?size@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIXZ", (void*)&msvcp60_str_size},
      {"??8std@@YA_NABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@0@PBD@Z", (void*)&msvcp60_str_eq_cstr},
      {"?_Xran@std@@YAXXZ", (void*)&msvcp60_xran},
      {"?_Xlen@std@@YAXXZ", (void*)&msvcp60_xlen},
      {"?npos@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@2IB", (void*)&g_msvcp60_string_npos},
      {"?_C@?1??_Nullstr@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@CAPBDXZ@4PADA", (void*)g_msvcp60_nullstr_c},
  };
  trt_module_register("msvcp60.dll", TRT_ROUTE_SYSTEM, k_msvcp60_fns,
                      (int)(sizeof(k_msvcp60_fns) / sizeof(k_msvcp60_fns[0])));
  return 0;
}

// Run 423: vccorlib110.dll (the WinRT C++/CX runtime) had NO module at all.
// ilomilo-plus imports 48 of its names, launched three times, returned code19
// (x86_execution) with 0 presents, so nothing the game builds from C++/CX ever
// started. The honesty rules this table follows:
//   - Heap::Allocate/Free and AllocateException/FreeException really allocate
//     and free on the guest CRT heap (crt_malloc/crt_free).
//   - __abi_FailFast and every __abi_WinRTraise*Exception never return on
//     Windows: they log the exception kind (and the HRESULT for the COM form)
//     and terminate, like msvcp60 _Xran/_Xlen and msvcrt raise/_invoke_watson.
//   - The C++/CX ref-class layout is NOT established in this codebase, so the
//     ref-class ctors never write guest fields: they record the instance in a
//     side table keyed by the guest `this` and hand `this` back (the same
//     honest-fail shape wmvcore/mantle use).
//   - Anything with no model behind it (Platform::String, Platform::Type,
//     boxing) returns null AND logs, so the next telemetry run names the real
//     blocker instead of a silent zero.
// The PE32 trap lane (x86_bridge.cpp) implements the same semantics with
// guest memory and guest-width values.
namespace {

struct vccorlib_event_source {
  std::vector<void*> targets;
  std::vector<i64> tokens;
};

std::mutex g_vccorlib_mu;
std::unordered_map<void*, vccorlib_event_source> g_vccorlib_events;
// Guest ref-class instances, keyed by the guest `this`.
std::unordered_map<void*, u32> g_vccorlib_instances;
// Exception records created by CreateException/ReCreateException, keyed by the
// guest-heap token handed back.
std::unordered_map<void*, i32> g_vccorlib_exceptions;
i64 g_vccorlib_next_token = 0;

// A documented-null must name itself in the log the first few times instead of
// returning 0 in silence.
void vccorlib_note(const char* line) {
  static std::mutex mu;
  static std::unordered_map<std::string, unsigned> seen;
  std::lock_guard<std::mutex> lk(mu);
  if (seen[line]++ < 3) trt_core_log(line);
}

}  // namespace

// Terminate the guest with the exception named. Never returns.
static void vccorlib_terminate(u64 caller, const char* kind, i32 hr, bool has_hr) {
  char line[192];
  if (has_hr)
    snprintf(line, sizeof(line), "vccorlib110: %s(hr=0x%08x) -> ExitProcess(3)",
             kind, (u32)hr);
  else
    snprintf(line, sizeof(line), "vccorlib110: %s -> ExitProcess(3)", kind);
  trt_core_log(line);
  crt_exit_via(3, caller, kind);
}

// One stub per raise name (the mangled ABI differs only in the HRESULT arg).
#define VCCORLIB_RAISE0(fname, kind)                                  \
  static void TRT_GUEST_ABI fname(void) {                             \
    vccorlib_terminate(CRT_GUEST_CALLER(), kind, 0, false);            \
  }
VCCORLIB_RAISE0(vccorlib_raise_access_denied, "__abi_WinRTraiseAccessDeniedException")
VCCORLIB_RAISE0(vccorlib_raise_out_of_memory, "__abi_WinRTraiseOutOfMemoryException")
VCCORLIB_RAISE0(vccorlib_raise_null_reference, "__abi_WinRTraiseNullReferenceException")
VCCORLIB_RAISE0(vccorlib_raise_wrong_thread, "__abi_WinRTraiseWrongThreadException")
VCCORLIB_RAISE0(vccorlib_raise_out_of_bounds, "__abi_WinRTraiseOutOfBoundsException")
VCCORLIB_RAISE0(vccorlib_raise_disconnected, "__abi_WinRTraiseDisconnectedException")
VCCORLIB_RAISE0(vccorlib_raise_not_implemented, "__abi_WinRTraiseNotImplementedException")
VCCORLIB_RAISE0(vccorlib_raise_class_not_registered, "__abi_WinRTraiseClassNotRegisteredException")
VCCORLIB_RAISE0(vccorlib_raise_invalid_cast, "__abi_WinRTraiseInvalidCastException")
VCCORLIB_RAISE0(vccorlib_raise_operation_canceled, "__abi_WinRTraiseOperationCanceledException")
VCCORLIB_RAISE0(vccorlib_raise_changed_state, "__abi_WinRTraiseChangedStateException")
VCCORLIB_RAISE0(vccorlib_raise_failure, "__abi_WinRTraiseFailureException")
VCCORLIB_RAISE0(vccorlib_raise_invalid_argument, "__abi_WinRTraiseInvalidArgumentException")
VCCORLIB_RAISE0(vccorlib_raise_object_disposed, "__abi_WinRTraiseObjectDisposedException")
#undef VCCORLIB_RAISE0

static void TRT_GUEST_ABI vccorlib_raise_com(i32 hr) {
  vccorlib_terminate(CRT_GUEST_CALLER(), "__abi_WinRTraiseCOMException", hr, true);
}

// __abi_FailFast is a non-continuable abort: same honest stop, no unwinding.
static void TRT_GUEST_ABI vccorlib_fail_fast(void) {
  vccorlib_terminate(CRT_GUEST_CALLER(), "__abi_FailFast", 0, false);
}

// ---- guest heap ----------------------------------------------------------
static void* TRT_GUEST_ABI vccorlib_heap_allocate(u32 size) {
  return crt_malloc(size);
}
static void TRT_GUEST_ABI vccorlib_heap_free(void* p) {
  crt_free(p);
}

// ---- EventSource target tables -------------------------------------------
// Keyed by the source slot pointer the guest passes. The EventLock argument is
// IGNORED: this bridge has no guest lock primitive, and a single-threaded raise
// is the common case, so the host mutex serialises the table instead.
static void TRT_GUEST_ABI vccorlib_eventsource_initialize(void* source) {
  std::lock_guard<std::mutex> lk(g_vccorlib_mu);
  g_vccorlib_events[source] = vccorlib_event_source();
}
static void TRT_GUEST_ABI vccorlib_eventsource_uninitialize(void* source) {
  std::lock_guard<std::mutex> lk(g_vccorlib_mu);
  g_vccorlib_events.erase(source);
}
static i64 TRT_GUEST_ABI vccorlib_eventsource_add(void* source, void* target,
                                                  void* /*lock*/) {
  std::lock_guard<std::mutex> lk(g_vccorlib_mu);
  vccorlib_event_source& src = g_vccorlib_events[source];
  const i64 token = ++g_vccorlib_next_token;  // unique and nonzero
  src.targets.push_back(target);
  src.tokens.push_back(token);
  return token;
}
static void TRT_GUEST_ABI vccorlib_eventsource_remove(void* source,
                                                      void* /*lock*/, i64 token) {
  std::lock_guard<std::mutex> lk(g_vccorlib_mu);
  auto it = g_vccorlib_events.find(source);
  if (it == g_vccorlib_events.end()) return;
  for (size_t i = 0; i < it->second.tokens.size(); ++i) {
    if (it->second.tokens[i] != token) continue;
    it->second.tokens.erase(it->second.tokens.begin() + (long)i);
    it->second.targets.erase(it->second.targets.begin() + (long)i);
    return;
  }
}
static void** TRT_GUEST_ABI vccorlib_eventsource_get_target_array(
    void* source, void* /*lock*/) {
  std::lock_guard<std::mutex> lk(g_vccorlib_mu);
  auto it = g_vccorlib_events.find(source);
  if (it == g_vccorlib_events.end() || it->second.targets.empty()) return nullptr;
  return it->second.targets.data();
}
static u32 TRT_GUEST_ABI vccorlib_eventsource_get_target_array_size(void* source) {
  std::lock_guard<std::mutex> lk(g_vccorlib_mu);
  auto it = g_vccorlib_events.find(source);
  return it == g_vccorlib_events.end() ? 0u : (u32)it->second.targets.size();
}
static void* TRT_GUEST_ABI vccorlib_eventsource_get_target_array_event(
    void* source, u32 index) {
  std::lock_guard<std::mutex> lk(g_vccorlib_mu);
  auto it = g_vccorlib_events.find(source);
  if (it == g_vccorlib_events.end() || index >= it->second.targets.size())
    return nullptr;
  return it->second.targets[index];
}

// ---- ref-class ctors ------------------------------------------------------
// No guest field is written: the instance is recorded and `this` returned.
#define VCCORLIB_CTOR(fname, kind)                                   \
  static void* TRT_GUEST_ABI fname(void* self) {                     \
    if (self) {                                                      \
      std::lock_guard<std::mutex> lk(g_vccorlib_mu);                  \
      g_vccorlib_instances[self] = kind;                              \
    }                                                                \
    return self;                                                     \
  }
VCCORLIB_CTOR(vccorlib_object_ctor, 1)
VCCORLIB_CTOR(vccorlib_delegate_ctor, 2)
VCCORLIB_CTOR(vccorlib_failure_exception_ctor, 3)
VCCORLIB_CTOR(vccorlib_out_of_memory_exception_ctor, 4)
VCCORLIB_CTOR(vccorlib_disconnected_exception_ctor, 5)
VCCORLIB_CTOR(vccorlib_changed_state_exception_ctor, 6)
VCCORLIB_CTOR(vccorlib_null_reference_exception_ctor, 7)
VCCORLIB_CTOR(vccorlib_out_of_bounds_exception_ctor, 8)
#undef VCCORLIB_CTOR

// ---- casts and exception records -----------------------------------------
// Platform::String is a ref-counted Platform::Object subclass; with no String
// model here the cast is identity on the token.
static void* TRT_GUEST_ABI vccorlib_cast_string_to_object(void* str) {
  return str;
}
static void* TRT_GUEST_ABI vccorlib_cast_object_to_string(int throw_if_not_string,
                                                          void* obj) {
  if (!obj && throw_if_not_string) {
    // E_NOINTERFACE surfaced as InvalidCastException, exactly as C++/CX does.
    vccorlib_terminate(CRT_GUEST_CALLER(),
                       "__abi_cast_Object_to_String(null, throw)", (i32)0x80004002u,
                       true);
    return nullptr;
  }
  return obj;
}

// CreateException/ReCreateException hand back a side-table record in guest-heap
// memory carrying the HRESULT; no Platform::Exception field layout is assumed.
static void* TRT_GUEST_ABI vccorlib_create_exception(i32 hr) {
  void* rec = crt_calloc(1, 16);
  if (!rec) return nullptr;
  std::lock_guard<std::mutex> lk(g_vccorlib_mu);
  g_vccorlib_exceptions[rec] = hr;
  return rec;
}
static i32 TRT_GUEST_ABI vccorlib_recreate_from_exception(void* e) {
  std::lock_guard<std::mutex> lk(g_vccorlib_mu);
  auto it = g_vccorlib_exceptions.find(e);
  if (it == g_vccorlib_exceptions.end()) {
    vccorlib_note("vccorlib110: ReCreateFromException on an unknown record -> E_FAIL");
    return (i32)0x80004005u;
  }
  return it->second;
}

// ---- documented nulls ----------------------------------------------------
static void* TRT_GUEST_ABI vccorlib_exception_message(void* /*self*/) {
  vccorlib_note("vccorlib110: Exception::Message::get -> null "
                "(no Platform::String model)");
  return nullptr;
}
static void* TRT_GUEST_ABI vccorlib_int32_to_string(void* /*self*/) {
  vccorlib_note("vccorlib110: int32::ToString -> null "
                "(no Platform::String model)");
  return nullptr;
}
static void* TRT_GUEST_ABI vccorlib_object_to_string(void* /*obj*/,
                                                     int /*throw_if_null*/) {
  vccorlib_note("vccorlib110: __abi_ObjectToString -> null "
                "(no Platform::String model)");
  return nullptr;
}
static void* TRT_GUEST_ABI vccorlib_make_type_id(const void* /*desc*/) {
  vccorlib_note("vccorlib110: __abi_make_type_id -> null "
                "(no C++/CX type model)");
  return nullptr;
}
static void* TRT_GUEST_ABI vccorlib_create_value(void* /*type*/,
                                                 const void* /*value*/) {
  vccorlib_note("vccorlib110: CreateValue -> null Object (boxing unsupported)");
  return nullptr;
}
static void* TRT_GUEST_ABI vccorlib_get_ibox_vtable(void* /*box*/) {
  vccorlib_note("vccorlib110: GetIBoxVtable -> null (boxing unsupported)");
  return nullptr;
}
static void* TRT_GUEST_ABI vccorlib_get_ibox_array_vtable(void* /*box*/) {
  vccorlib_note("vccorlib110: GetIBoxArrayVtable -> null (boxing unsupported)");
  return nullptr;
}

// GetCmdArguments(int* argc) -> wchar_t**: the host CRT table tracks exactly
// one wide argv (g_wargv_arr, the same array __wgetmainargs hands out); there
// is no wide command-line string here to split, so argc is that argv's count.
// The PE32 lane splits the wider argv it already builds (x86_crt_ensure_argv).
static u16** TRT_GUEST_ABI vccorlib_get_cmd_arguments(i32* argc) {
  if (argc) *argc = 1;
  return g_wargv_arr;
}

extern "C" int trt_bridge_register_vccorlib110(void) {
  static const trt_named_fn k_vccorlib110_fns[] = {
      // raise family: never returns
      {"?__abi_WinRTraiseAccessDeniedException@@YGXXZ", (void*)&vccorlib_raise_access_denied},
      {"?__abi_WinRTraiseOutOfMemoryException@@YGXXZ", (void*)&vccorlib_raise_out_of_memory},
      {"?__abi_WinRTraiseCOMException@@YGXJ@Z", (void*)&vccorlib_raise_com},
      {"?__abi_WinRTraiseNullReferenceException@@YGXXZ", (void*)&vccorlib_raise_null_reference},
      {"?__abi_WinRTraiseWrongThreadException@@YGXXZ", (void*)&vccorlib_raise_wrong_thread},
      {"?__abi_WinRTraiseOutOfBoundsException@@YGXXZ", (void*)&vccorlib_raise_out_of_bounds},
      {"?__abi_WinRTraiseDisconnectedException@@YGXXZ", (void*)&vccorlib_raise_disconnected},
      {"?__abi_WinRTraiseNotImplementedException@@YGXXZ", (void*)&vccorlib_raise_not_implemented},
      {"?__abi_FailFast@@YGXXZ", (void*)&vccorlib_fail_fast},
      {"?__abi_WinRTraiseClassNotRegisteredException@@YGXXZ", (void*)&vccorlib_raise_class_not_registered},
      {"?__abi_WinRTraiseInvalidCastException@@YGXXZ", (void*)&vccorlib_raise_invalid_cast},
      {"?__abi_WinRTraiseOperationCanceledException@@YGXXZ", (void*)&vccorlib_raise_operation_canceled},
      {"?__abi_WinRTraiseChangedStateException@@YGXXZ", (void*)&vccorlib_raise_changed_state},
      {"?__abi_WinRTraiseFailureException@@YGXXZ", (void*)&vccorlib_raise_failure},
      {"?__abi_WinRTraiseInvalidArgumentException@@YGXXZ", (void*)&vccorlib_raise_invalid_argument},
      {"?__abi_WinRTraiseObjectDisposedException@@YGXXZ", (void*)&vccorlib_raise_object_disposed},
      // ref-class ctors: side-table record only, `this` returned
      {"??0Object@Platform@@Q$AAA@XZ", (void*)&vccorlib_object_ctor},
      {"??0Delegate@Platform@@Q$AAA@XZ", (void*)&vccorlib_delegate_ctor},
      {"??0FailureException@Platform@@Q$AAA@XZ", (void*)&vccorlib_failure_exception_ctor},
      {"??0OutOfMemoryException@Platform@@Q$AAA@XZ", (void*)&vccorlib_out_of_memory_exception_ctor},
      {"??0DisconnectedException@Platform@@Q$AAA@XZ", (void*)&vccorlib_disconnected_exception_ctor},
      {"??0ChangedStateException@Platform@@Q$AAA@XZ", (void*)&vccorlib_changed_state_exception_ctor},
      {"??0NullReferenceException@Platform@@Q$AAA@XZ", (void*)&vccorlib_null_reference_exception_ctor},
      {"??0OutOfBoundsException@Platform@@Q$AAA@XZ", (void*)&vccorlib_out_of_bounds_exception_ctor},
      // guest heap
      {"?Allocate@Heap@Details@Platform@@SAPAXI@Z", (void*)&vccorlib_heap_allocate},
      {"?Free@Heap@Details@Platform@@SAXPAX@Z", (void*)&vccorlib_heap_free},
      {"?AllocateException@Heap@Details@Platform@@SAPAXI@Z", (void*)&vccorlib_heap_allocate},
      {"?FreeException@Heap@Details@Platform@@SAXPAX@Z", (void*)&vccorlib_heap_free},
      // EventSource target tables (the truncated telemetry names are registered
      // in their full standard form; the PE32 lane prefix-matches variants)
      {"?EventSourceInitialize@Details@Platform@@YGXPAPAX@Z", (void*)&vccorlib_eventsource_initialize},
      {"?EventSourceUninitialize@Details@Platform@@YGXPAPAX@Z", (void*)&vccorlib_eventsource_uninitialize},
      {"?EventSourceGetTargetArrayEvent@Details@Platform@@YGPAXPAXI@Z", (void*)&vccorlib_eventsource_get_target_array_event},
      {"?EventSourceGetTargetArray@Details@Platform@@YGPAXPAXPAUEventLock@12@@Z", (void*)&vccorlib_eventsource_get_target_array},
      {"?EventSourceGetTargetArraySize@Details@Platform@@YGIPAX@Z", (void*)&vccorlib_eventsource_get_target_array_size},
      {"?EventSourceAdd@Details@Platform@@YG?AVEventRegistrationToken@Foundation@Windows@@PAPAXPAXPAUEventLock@12@@Z", (void*)&vccorlib_eventsource_add},
      {"?EventSourceRemove@Details@Platform@@YGXPAPAXPAUEventLock@12@VEventRegistrationToken@Foundation@Windows@@@Z", (void*)&vccorlib_eventsource_remove},
      // exceptions
      {"?CreateException@Exception@Platform@@SAP$AAV12@H@Z", (void*)&vccorlib_create_exception},
      {"?ReCreateException@Exception@Platform@@SAP$AAV12@H@Z", (void*)&vccorlib_create_exception},
      {"?ReCreateFromException@Details@Platform@@YGJP$AAVException@2@@Z", (void*)&vccorlib_recreate_from_exception},
      {"?get@Message@Exception@Platform@@Q$AAAP$AAVString@3@XZ", (void*)&vccorlib_exception_message},
      // casts (identity: String is an Object subclass)
      {"?__abi_cast_String_to_Object@__abi_details@@YGP$AAVObject@Platform@@P$AAVString@2@@Z", (void*)&vccorlib_cast_string_to_object},
      {"?__abi_cast_Object_to_String@__abi_details@@YGP$AAVString@Platform@@_NP$AAVObject@2@@Z", (void*)&vccorlib_cast_object_to_string},
      // documented nulls
      {"?ToString@int32@default@@QAAP$AAVString@Platform@@XZ", (void*)&vccorlib_int32_to_string},
      {"?__abi_ObjectToString@__abi_details@@YGP$AAVString@Platform@@P$AAVObject@3@_N@Z", (void*)&vccorlib_object_to_string},
      {"?__abi_make_type_id@@YGP$AAVType@Platform@@ABU__abi_type_descriptor@@@Z", (void*)&vccorlib_make_type_id},
      {"?CreateValue@Details@Platform@@YGP$AAVObject@2@P$AAVType@2@PBX@Z", (void*)&vccorlib_create_value},
      {"?GetIBoxVtable@Details@Platform@@YGPAXPAX@Z", (void*)&vccorlib_get_ibox_vtable},
      {"?GetIBoxArrayVtable@Details@Platform@@YGPAXPAX@Z", (void*)&vccorlib_get_ibox_array_vtable},
      // startup
      {"?GetCmdArguments@Details@Platform@@YAPAPA_WPAH@Z", (void*)&vccorlib_get_cmd_arguments},
  };
  trt_module_register("vccorlib110.dll", TRT_ROUTE_SYSTEM, k_vccorlib110_fns,
                      (int)(sizeof(k_vccorlib110_fns) / sizeof(k_vccorlib110_fns[0])));
  return 0;
}

// Run 376: msvcp90.dll (VS2008 C++ runtime) had NO module at all. Telemetry:
// novetus-windows-beta returned code11 (native_mapping) and Dont Starve
// Together returned code19 on released 0.2.71.0, both naming ~50 missing
// MSVCP90 imports while msvcr90.dll already resolved. VS2008 basic_string
// layout is identical to VS2005, so the msvcp80 impls above serve the same
// mangled names; the string/iostream ops below are the rest of the union
// of the two games' import sets. Telemetry truncates mangled names at 80
// chars, so the free-operator names carry candidate reconstructions (dead
// entries never match an import; the x86 bridge prefix-matches them).
static void msvcp90_str_set(msvcp80_string_a* self, const char* src, u32 len) {
  if (self->myres >= 16u && self->bx.ptr) crt_free(self->bx.ptr);
  self->pad = 0;
  if (len < 16u) {
    if (len && src) memcpy(self->bx.buf, src, len);
    self->bx.buf[len] = '\0';
    self->mysize = len;
    self->myres = 15u;
  } else {
    char* p = static_cast<char*>(crt_malloc(len + 1u));
    if (!p) { self->bx.buf[0] = '\0'; self->mysize = 0; self->myres = 15u; return; }
    if (src) memcpy(p, src, len);
    p[len] = '\0';
    self->bx.ptr = p;
    self->mysize = len;
    self->myres = len;
  }
}
static void* TRT_GUEST_ABI msvcp90_str_ctor_default(msvcp80_string_a* self) {
  if (!self) return nullptr;
  self->pad = 0; self->bx.buf[0] = '\0'; self->mysize = 0; self->myres = 15u;
  return self;
}
static void* TRT_GUEST_ABI msvcp90_str_assign_cstr_n(msvcp80_string_a* self,
    const char* src, u32 len) {
  if (!self) return nullptr;
  // src may alias self's buffer; copy out first when it does.
  const char* cur = msvcp80_str_ptr(self);
  if (src && src >= cur && src < cur + self->mysize + 1u) {
    char* tmp = static_cast<char*>(crt_malloc(len + 1u));
    if (tmp) { memcpy(tmp, src, len); tmp[len] = '\0';
               msvcp90_str_set(self, tmp, len); crt_free(tmp); return self; }
  }
  msvcp90_str_set(self, src, len);
  return self;
}
static void* TRT_GUEST_ABI msvcp90_str_assign_str(msvcp80_string_a* self,
    const msvcp80_string_a* other) {
  if (!self || self == other) return self;
  return msvcp90_str_assign_cstr_n(self, other ? msvcp80_str_ptr(other) : "",
                                   other ? other->mysize : 0u);
}
static void* TRT_GUEST_ABI msvcp90_str_assign_cstr(msvcp80_string_a* self,
    const char* src) {
  return msvcp90_str_assign_cstr_n(self, src, src ? (u32)strlen(src) : 0u);
}
static void* TRT_GUEST_ABI msvcp90_str_append_buf(msvcp80_string_a* self,
    const char* src, u32 len) {
  if (!self) return nullptr;
  const u32 old = self->mysize;
  char* tmp = static_cast<char*>(crt_malloc(old + len + 1u));
  if (!tmp) return self;
  if (old) memcpy(tmp, msvcp80_str_ptr(self), old);
  if (len && src) memcpy(tmp + old, src, len);
  tmp[old + len] = '\0';
  msvcp90_str_set(self, tmp, old + len);
  crt_free(tmp);
  return self;
}
static void* TRT_GUEST_ABI msvcp90_str_append_str(msvcp80_string_a* self,
    const msvcp80_string_a* other) {
  return msvcp90_str_append_buf(self, other ? msvcp80_str_ptr(other) : "",
                                other ? other->mysize : 0u);
}
static void* TRT_GUEST_ABI msvcp90_str_append_cstr(msvcp80_string_a* self,
    const char* src) {
  return msvcp90_str_append_buf(self, src, src ? (u32)strlen(src) : 0u);
}
static void* TRT_GUEST_ABI msvcp90_str_erase(msvcp80_string_a* self, u32 off,
    u32 count) {
  if (!self) return nullptr;
  if (off >= self->mysize) return self;
  const u32 avail = self->mysize - off;
  const u32 n = count < avail ? count : avail;
  char* tmp = static_cast<char*>(crt_malloc(self->mysize - n + 1u));
  if (!tmp) return self;
  const char* cur = msvcp80_str_ptr(self);
  memcpy(tmp, cur, off);
  memcpy(tmp + off, cur + off + n, self->mysize - off - n);
  tmp[self->mysize - n] = '\0';
  msvcp90_str_set(self, tmp, self->mysize - n);
  crt_free(tmp);
  return self;
}
static void* TRT_GUEST_ABI msvcp90_str_replace_cstr(msvcp80_string_a* self,
    u32 off, u32 count, const char* src) {
  if (!self) return nullptr;
  if (off > self->mysize) off = self->mysize;
  const u32 avail = self->mysize - off;
  const u32 n = count < avail ? count : avail;
  const u32 slen = src ? (u32)strlen(src) : 0u;
  const u32 total = self->mysize - n + slen;
  char* tmp = static_cast<char*>(crt_malloc(total + 1u));
  if (!tmp) return self;
  const char* cur = msvcp80_str_ptr(self);
  memcpy(tmp, cur, off);
  if (slen) memcpy(tmp + off, src, slen);
  memcpy(tmp + off + slen, cur + off + n, self->mysize - off - n);
  tmp[total] = '\0';
  msvcp90_str_set(self, tmp, total);
  crt_free(tmp);
  return self;
}
static void TRT_GUEST_ABI msvcp90_str_clear(msvcp80_string_a* self) {
  if (!self) return;
  if (self->myres >= 16u && self->bx.ptr) self->bx.ptr[0] = '\0';
  else self->bx.buf[0] = '\0';
  self->mysize = 0;
}
static void TRT_GUEST_ABI msvcp90_str_swap(msvcp80_string_a* self,
    msvcp80_string_a* other) {
  if (!self || !other || self == other) return;
  const msvcp80_string_a tmp = *self;
  *self = *other;
  *other = tmp;
}
static u32 TRT_GUEST_ABI msvcp90_str_find(const msvcp80_string_a* self,
    const char* needle, u32 off, u32 count) {
  if (!self || !needle) return 0xFFFFFFFFu;
  const char* hay = msvcp80_str_ptr(self);
  if (count == 0) return off <= self->mysize ? off : 0xFFFFFFFFu;
  if (off + count > self->mysize) return 0xFFFFFFFFu;
  for (u32 i = off; i + count <= self->mysize; ++i)
    if (memcmp(hay + i, needle, count) == 0) return i;
  return 0xFFFFFFFFu;
}
static u32 TRT_GUEST_ABI msvcp90_str_rfind(const msvcp80_string_a* self,
    const char* needle, u32 off, u32 count) {
  if (!self || !needle) return 0xFFFFFFFFu;
  const char* hay = msvcp80_str_ptr(self);
  if (count == 0) return off < self->mysize ? off : self->mysize;
  if (count > self->mysize) return 0xFFFFFFFFu;
  u32 start = self->mysize - count;
  if (off < start) start = off;
  for (u32 i = start + 1u; i-- > 0;)
    if (memcmp(hay + i, needle, count) == 0) return i;
  return 0xFFFFFFFFu;
}
static i32 msvcp90_cmp_buf(const char* a, u32 alen, const char* b, u32 blen) {
  const u32 n = alen < blen ? alen : blen;
  const int c = n ? memcmp(a, b, n) : 0;
  if (c) return c < 0 ? -1 : 1;
  return alen == blen ? 0 : (alen < blen ? -1 : 1);
}
static i32 TRT_GUEST_ABI msvcp90_str_compare_cstr_n(
    const msvcp80_string_a* self, u32 off, u32 count, const char* src,
    u32 slen) {
  if (!self) return -1;
  if (off > self->mysize) off = self->mysize;
  const u32 avail = self->mysize - off;
  const u32 n = count < avail ? count : avail;
  return msvcp90_cmp_buf(msvcp80_str_ptr(self) + off, n, src ? src : "", slen);
}
static i32 TRT_GUEST_ABI msvcp90_str_compare_str(
    const msvcp80_string_a* self, u32 off, u32 count,
    const msvcp80_string_a* other) {
  return msvcp90_str_compare_cstr_n(self, off, count,
      other ? msvcp80_str_ptr(other) : "", other ? other->mysize : 0u);
}
static u8 TRT_GUEST_ABI msvcp90_str_eq(const msvcp80_string_a* a,
    const msvcp80_string_a* b) {
  if (!a || !b) return a == b ? 1u : 0u;
  return msvcp90_cmp_buf(msvcp80_str_ptr(a), a->mysize,
                         msvcp80_str_ptr(b), b->mysize) == 0 ? 1u : 0u;
}
static u8 TRT_GUEST_ABI msvcp90_str_lt(const msvcp80_string_a* a,
    const msvcp80_string_a* b) {
  if (!a || !b) return 0u;
  return msvcp90_cmp_buf(msvcp80_str_ptr(a), a->mysize,
                         msvcp80_str_ptr(b), b->mysize) < 0 ? 1u : 0u;
}
static void* TRT_GUEST_ABI msvcp90_str_plus_str(msvcp80_string_a* out,
    const msvcp80_string_a* a, const msvcp80_string_a* b) {
  if (!out) return nullptr;
  msvcp90_str_ctor_default(out);
  msvcp90_str_append_str(out, a);
  msvcp90_str_append_str(out, b);
  return out;
}
static void* TRT_GUEST_ABI msvcp90_str_plus_cstr(msvcp80_string_a* out,
    const msvcp80_string_a* a, const char* b) {
  if (!out) return nullptr;
  msvcp90_str_ctor_default(out);
  msvcp90_str_append_str(out, a);
  msvcp90_str_append_cstr(out, b);
  return out;
}
static void* TRT_GUEST_ABI msvcp90_cstr_plus_str(msvcp80_string_a* out,
    const char* a, const msvcp80_string_a* b) {
  if (!out) return nullptr;
  msvcp90_str_ctor_default(out);
  msvcp90_str_append_cstr(out, a);
  msvcp90_str_append_str(out, b);
  return out;
}
static i32 TRT_GUEST_ABI msvcp90_traits_compare(const char* a, const char* b,
    u32 n) {
  if (!n) return 0;
  if (!a || !b) return a == b ? 0 : (a ? 1 : -1);
  const int c = memcmp(a, b, n);
  return c < 0 ? -1 : (c > 0 ? 1 : 0);
}
static u32 TRT_GUEST_ABI msvcp90_traits_length(const char* s) {
  return s ? (u32)strlen(s) : 0u;
}
static u8 TRT_GUEST_ABI msvcp90_traits_eq_int_type(const i32* a, const i32* b) {
  return (a && b && *a == *b) ? 1u : 0u;
}
static i32 TRT_GUEST_ABI msvcp90_traits_eof(void) { return -1; }
static void TRT_GUEST_ABI msvcp90_xran(void) {
  msvcp_xout_of_range("invalid string position");
}
static void TRT_GUEST_ABI msvcp90_xlen(void) {
  msvcp_xlength_error("string too long");
}
static void TRT_GUEST_ABI msvcp90_mutex_lock(void* self) {
  pe64_mtx_lock(nullptr, as_va(self));
}
static void TRT_GUEST_ABI msvcp90_mutex_unlock(void* self) {
  pe64_mtx_unlock(nullptr, as_va(self));
}
static u32 TRT_GUEST_ABI msvcp90_limits_ulong_max(void) { return 0xFFFFFFFFu; }
static float TRT_GUEST_ABI msvcp90_limits_float_eps(void) {
  return 1.19209290e-07f;
}
static i32 g_msvcp90_badoff = -1;
// ostringstream / ios state, keyed by the guest object pointer. The guest
// constructs these objects with our ctors, so a side table is the honest
// backing store (same shape as the concrt140 guest-object maps).
struct msvcp90_ios_state {
  std::string buf;
  i32 width = 0;
  i32 flags = 0x201;  // skipws | dec, the ios_base defaults
  i32 state = 0;
  char fill = ' ';
};
static std::mutex g_msvcp90_ios_guard;
static std::unordered_map<void*, msvcp90_ios_state> g_msvcp90_ios;
static msvcp90_ios_state& msvcp90_ios_for(void* self) {
  return g_msvcp90_ios[self];
}
static void* TRT_GUEST_ABI msvcp90_oss_ctor(void* self, i32 /*mode*/) {
  if (!self) return nullptr;
  std::lock_guard<std::mutex> lk(g_msvcp90_ios_guard);
  g_msvcp90_ios[self] = msvcp90_ios_state{};
  return self;
}
static void TRT_GUEST_ABI msvcp90_oss_vbase_dtor(void* self) {
  std::lock_guard<std::mutex> lk(g_msvcp90_ios_guard);
  g_msvcp90_ios.erase(self);
}
static void* TRT_GUEST_ABI msvcp90_oss_str(void* self, msvcp80_string_a* out) {
  if (!out) return nullptr;
  std::string copy;
  {
    std::lock_guard<std::mutex> lk(g_msvcp90_ios_guard);
    auto it = g_msvcp90_ios.find(self);
    if (it != g_msvcp90_ios.end()) copy = it->second.buf;
  }
  msvcp90_str_ctor_default(out);
  msvcp90_str_append_buf(out, copy.data(), (u32)copy.size());
  return out;
}
static void* msvcp90_oss_append(void* self, const char* text, size_t len) {
  if (!self) return self;
  std::lock_guard<std::mutex> lk(g_msvcp90_ios_guard);
  msvcp90_ios_for(self).buf.append(text, len);
  return self;
}
static void* TRT_GUEST_ABI msvcp90_ostream_put_int(void* self, i32 v) {
  char tmp[32];
  const int n = snprintf(tmp, sizeof(tmp), "%d", v);
  return msvcp90_oss_append(self, tmp, n > 0 ? (size_t)n : 0u);
}
static void* TRT_GUEST_ABI msvcp90_ostream_put_float(void* self, float v) {
  char tmp[64];
  const int n = snprintf(tmp, sizeof(tmp), "%g", (double)v);
  return msvcp90_oss_append(self, tmp, n > 0 ? (size_t)n : 0u);
}
static void* TRT_GUEST_ABI msvcp90_ostream_put_ptr(void* self, const void* v) {
  char tmp[32];
  const int n = snprintf(tmp, sizeof(tmp), "%08X", (unsigned)(uintptr_t)v);
  return msvcp90_oss_append(self, tmp, n > 0 ? (size_t)n : 0u);
}
static void* TRT_GUEST_ABI msvcp90_ostream_put_str(void* self,
    const msvcp80_string_a* s) {
  if (!s) return self;
  return msvcp90_oss_append(self, msvcp80_str_ptr(s), s->mysize);
}
static void* TRT_GUEST_ABI msvcp90_ostream_seekp(void* self, i64 pos) {
  if (!self) return self;
  std::lock_guard<std::mutex> lk(g_msvcp90_ios_guard);
  auto& st = msvcp90_ios_for(self);
  if (pos >= 0 && (u64)pos < st.buf.size()) st.buf.resize((size_t)pos);
  return self;
}
static void* TRT_GUEST_ABI msvcp90_ostream_dtor(void* self) {
  std::lock_guard<std::mutex> lk(g_msvcp90_ios_guard);
  g_msvcp90_ios.erase(self);
  return self;
}
static u8 TRT_GUEST_ABI msvcp90_ios_good(void* self) {
  std::lock_guard<std::mutex> lk(g_msvcp90_ios_guard);
  auto it = g_msvcp90_ios.find(self);
  return (it == g_msvcp90_ios.end() || it->second.state == 0) ? 1u : 0u;
}
static i32 TRT_GUEST_ABI msvcp90_ios_width_get(void* self) {
  std::lock_guard<std::mutex> lk(g_msvcp90_ios_guard);
  auto it = g_msvcp90_ios.find(self);
  return it == g_msvcp90_ios.end() ? 0 : it->second.width;
}
static i32 TRT_GUEST_ABI msvcp90_ios_width_set(void* self, i32 w) {
  std::lock_guard<std::mutex> lk(g_msvcp90_ios_guard);
  auto& st = msvcp90_ios_for(self);
  const i32 old = st.width;
  st.width = w;
  return old;
}
static i32 TRT_GUEST_ABI msvcp90_ios_flags(void* self) {
  std::lock_guard<std::mutex> lk(g_msvcp90_ios_guard);
  auto it = g_msvcp90_ios.find(self);
  return it == g_msvcp90_ios.end() ? 0x201 : it->second.flags;
}
static char TRT_GUEST_ABI msvcp90_ios_fill(void* self) {
  std::lock_guard<std::mutex> lk(g_msvcp90_ios_guard);
  auto it = g_msvcp90_ios.find(self);
  return it == g_msvcp90_ios.end() ? ' ' : it->second.fill;
}
static void* TRT_GUEST_ABI msvcp90_ios_rdbuf(void* self) { return self; }
static void* TRT_GUEST_ABI msvcp90_ios_tie(void* /*self*/) { return nullptr; }
// VS2008 streamsize is int, not the VS2012+ i64: int-width wrappers.
static i32 TRT_GUEST_ABI msvcp90_sb_sputn(void* self, const char* s, i32 n) {
  return (i32)msvcp_sb_sputn(self, s, n);
}
static i32 TRT_GUEST_ABI msvcp90_sb_xsputn(void* self, const char* s, i32 n) {
  return (i32)msvcp_sb_xsputn(self, s, n);
}
static i32 TRT_GUEST_ABI msvcp90_sb_xsgetn(void* self, char* d, i32 n) {
  return (i32)msvcp_sb_xsgetn(self, d, n);
}
static i32 TRT_GUEST_ABI msvcp90_sb_xsgetn_s(void* self, char* d, i32 /*cap*/,
    i32 n) {
  return (i32)msvcp_sb_xsgetn(self, d, n);
}
static i32 TRT_GUEST_ABI msvcp90_sb_showmanyc(void* self) {
  return (i32)msvcp_sb_showmanyc(self);
}
static void* TRT_GUEST_ABI msvcp90_sb_setbuf(void* self, char* b, i32 n) {
  return msvcp_sb_setbuf(self, b, n);
}
extern "C" int trt_bridge_register_msvcp90(void) {
  static const trt_named_fn k_msvcp90_fns[] = {
      {"??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@XZ", (void*)&msvcp90_str_ctor_default},
      {"??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@PBD@Z", (void*)&msvcp80_str_ctor_cstr},
      {"??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@ABV01@@Z", (void*)&msvcp80_str_ctor_copy},
      {"??1?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@XZ", (void*)&msvcp80_str_dtor},
      {"??1?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@QAE@XZ", (void*)&msvcp80_wstr_dtor},
      {"?c_str@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEPBDXZ", (void*)&msvcp80_str_c_str},
      {"?substr@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBE?AV12@II@Z", (void*)&msvcp80_str_substr},
      {"?npos@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@2IB", (void*)&g_msvcp80_string_npos},
      {"??4?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV01@ABV01@@Z", (void*)&msvcp90_str_assign_str},
      {"??4?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV01@PBD@Z", (void*)&msvcp90_str_assign_cstr},
      {"??Y?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV01@ABV01@@Z", (void*)&msvcp90_str_append_str},
      {"??Y?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV01@PBD@Z", (void*)&msvcp90_str_append_cstr},
      {"?append@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@ABV12@@Z", (void*)&msvcp90_str_append_str},
      {"?append@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@PBD@Z", (void*)&msvcp90_str_append_cstr},
      {"?assign@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@PBDI@Z", (void*)&msvcp90_str_assign_cstr_n},
      {"?erase@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@II@Z", (void*)&msvcp90_str_erase},
      {"?replace@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEAAV12@IIPBD@Z", (void*)&msvcp90_str_replace_cstr},
      {"?clear@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEXXZ", (void*)&msvcp90_str_clear},
      {"?swap@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEXAAV12@@Z", (void*)&msvcp90_str_swap},
      {"?find@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIPBDII@Z", (void*)&msvcp90_str_find},
      {"?rfind@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEIPBDII@Z", (void*)&msvcp90_str_rfind},
      {"?compare@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEHIIPBDI@Z", (void*)&msvcp90_str_compare_cstr_n},
      {"?compare@?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBEHIIABV12@@Z", (void*)&msvcp90_str_compare_str},
      {"?compare@?$char_traits@D@std@@SAHPBD0I@Z", (void*)&msvcp90_traits_compare},
      {"?length@?$char_traits@D@std@@SAIPBD@Z", (void*)&msvcp90_traits_length},
      {"?eq_int_type@?$char_traits@D@std@@SA_NABH0@Z", (void*)&msvcp90_traits_eq_int_type},
      {"?eof@?$char_traits@D@std@@SAHXZ", (void*)&msvcp90_traits_eof},
      {"?_Xran@_String_base@std@@SAXXZ", (void*)&msvcp90_xran},
      {"?_Xlen@_String_base@std@@SAXXZ", (void*)&msvcp90_xlen},
      {"?allocate@?$allocator@D@std@@QAEPADI@Z", (void*)&msvcp80_alloc_allocate},
      {"?deallocate@?$allocator@D@std@@QAEXPADI@Z", (void*)&msvcp80_alloc_deallocate},
      {"?_Lock@_Mutex@std@@QAEXXZ", (void*)&msvcp90_mutex_lock},
      {"?_Unlock@_Mutex@std@@QAEXXZ", (void*)&msvcp90_mutex_unlock},
      {"?max@?$numeric_limits@K@std@@SAKXZ", (void*)&msvcp90_limits_ulong_max},
      {"?epsilon@?$numeric_limits@M@std@@SAMXZ", (void*)&msvcp90_limits_float_eps},
      {"?_BADOFF@std@@3JB", (void*)&g_msvcp90_badoff},
      {"?uncaught_exception@std@@YA_NXZ", (void*)&msvcp_uncaught_exception},
      {"??0?$basic_ostringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@H@Z", (void*)&msvcp90_oss_ctor},
      {"??_D?$basic_ostringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAEXXZ", (void*)&msvcp90_oss_vbase_dtor},
      {"?str@?$basic_ostringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBE?AV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@2@XZ", (void*)&msvcp90_oss_str},
      {"?str@?$basic_ostringstream@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QBE?AV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@1@@1@XZ", (void*)&msvcp90_oss_str},
      {"??1?$basic_ostream@DU?$char_traits@D@std@@@std@@UAE@XZ", (void*)&msvcp90_ostream_dtor},
      {"??1?$basic_streambuf@DU?$char_traits@D@std@@@std@@UAE@XZ", (void*)&msvcp_sb_dtor},
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@H@Z", (void*)&msvcp90_ostream_put_int},
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@M@Z", (void*)&msvcp90_ostream_put_float},
      {"??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV01@PBX@Z", (void*)&msvcp90_ostream_put_ptr},
      {"?flush@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV12@XZ", (void*)&msvcp_basic_ostream_flush},
      {"?_Osfx@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEXXZ", (void*)&msvcp_basic_ostream_osfx},
      {"?seekp@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAEAAV12@V?$fpos@H@2@@Z", (void*)&msvcp90_ostream_seekp},
      {"?tellp@?$basic_ostream@DU?$char_traits@D@std@@@std@@QAE?AV?$fpos@H@2@XZ", (void*)&msvcp120_basic_ostream_tellp},
      {"?good@ios_base@std@@QBE_NXZ", (void*)&msvcp90_ios_good},
      {"?width@ios_base@std@@QBEHXZ", (void*)&msvcp90_ios_width_get},
      {"?width@ios_base@std@@QAEHH@Z", (void*)&msvcp90_ios_width_set},
      {"?flags@ios_base@std@@QBEHXZ", (void*)&msvcp90_ios_flags},
      {"?fill@?$basic_ios@DU?$char_traits@D@std@@@std@@QBEDXZ", (void*)&msvcp90_ios_fill},
      {"?rdbuf@?$basic_ios@DU?$char_traits@D@std@@@std@@QBEPAV?$basic_streambuf@DU?$char_traits@D@std@@@2@XZ", (void*)&msvcp90_ios_rdbuf},
      {"?tie@?$basic_ios@DU?$char_traits@D@std@@@std@@QBEPAV?$basic_ostream@DU?$char_traits@D@std@@@2@XZ", (void*)&msvcp90_ios_tie},
      {"?setstate@?$basic_ios@DU?$char_traits@D@std@@@std@@QAEXH_N@Z", (void*)&msvcp_basic_ios_setstate},
      {"?_Lock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEXXZ", (void*)&msvcp_sb_lock},
      {"?_Unlock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEXXZ", (void*)&msvcp_sb_unlock},
      {"?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHD@Z", (void*)&msvcp_sb_sputc},
      {"?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QAEHPBDH@Z", (void*)&msvcp90_sb_sputn},
      {"?xsputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHPBDH@Z", (void*)&msvcp90_sb_xsputn},
      {"?xsgetn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHPADH@Z", (void*)&msvcp90_sb_xsgetn},
      {"?_Xsgetn_s@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHPADIH@Z", (void*)&msvcp90_sb_xsgetn_s},
      {"?showmanyc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHXZ", (void*)&msvcp90_sb_showmanyc},
      {"?uflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHXZ", (void*)&msvcp_sb_uflow},
      {"?sync@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEHXZ", (void*)&msvcp_sb_sync},
      {"?setbuf@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEPAV12@PADH@Z", (void*)&msvcp90_sb_setbuf},
      {"?imbue@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MAEXABVlocale@2@@Z", (void*)&msvcp_sb_imbue},
      // Free operators: candidate reconstructions of the 80-char-truncated
      // telemetry names (see header comment).
      {"??$?8DU?$char_traits@D@std@@V?$allocator@D@1@@std@@YA_NABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@0@0@Z", (void*)&msvcp90_str_eq},
      {"??$?8DU?$char_traits@D@std@@V?$allocator@D@1@@std@@YA_NABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@1@@1@0@Z", (void*)&msvcp90_str_eq},
      {"??$?MDU?$char_traits@D@std@@V?$allocator@D@1@@std@@YA_NABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@0@0@Z", (void*)&msvcp90_str_lt},
      {"??$?MDU?$char_traits@D@std@@V?$allocator@D@1@@std@@YA_NABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@1@@1@0@Z", (void*)&msvcp90_str_lt},
      {"??$?HDU?$char_traits@D@std@@V?$allocator@D@1@@std@@YA?AV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@0@ABV10@0@Z", (void*)&msvcp90_str_plus_str},
      {"??$?HDU?$char_traits@D@std@@V?$allocator@D@1@@std@@YA?AV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@0@ABV10@PBD@Z", (void*)&msvcp90_str_plus_cstr},
      {"??$?HDU?$char_traits@D@std@@V?$allocator@D@1@@std@@YA?AV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@0@PBDABV10@@Z", (void*)&msvcp90_cstr_plus_str},
      {"??$?6DU?$char_traits@D@std@@V?$allocator@D@1@@std@@YAAAV?$basic_ostream@DU?$char_traits@D@std@@@0@AAV10@ABV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@0@@Z", (void*)&msvcp90_ostream_put_str},
  };
  trt_module_register("msvcp90.dll", TRT_ROUTE_SYSTEM, k_msvcp90_fns,
                      (int)(sizeof(k_msvcp90_fns) / sizeof(k_msvcp90_fns[0])));
  return 0;
}

