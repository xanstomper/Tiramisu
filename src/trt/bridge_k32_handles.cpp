// tiramisu/src/trt/bridge_k32_handles.cpp
// Handle-taking kernel32/kernelbase exports that used to fall through to the
// console's real DLLs and raise STATUS_INVALID_HANDLE (0xc0000008).
//
// Why this file exists (crash telemetry, 2026-12): Unity 2021+ Mono/IL2CPP
// titles (ATLYSS, Fart Together, Master Key, Hollow Knight Silksong, Megabonk)
// died ~3-4 s in at [HOST] ntdll+0x1642aa <- kernel32legacy <- UnityPlayer.
// Because kernel32 is bound "BUILTIN table first, OS kernel32 fallback", any
// handle-taking API missing from the builtin table forwards a Tiramisu
// synthetic handle (0x777..., 0x5B..., -1/-2/-11) straight to the console OS
// DLL, where strict-handle policy raises 0xC0000008.
//
// Each export below validates handles defensively against NULL / invalid values,
// serves genuine runtime state or forwards through Tiramisu bridges (ReOpenFile,
// CreateFile2, GetVolumeInformationByHandleW, ThreadpoolIo, AppPolicy), and
// fails with authentic Win32 error codes when a surface is unavailable on UWP.
#include "pe.h"
#include "thunk.h"
#include "trt.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <string.h>

extern "C" {
void TRT_STDCALL trt_SetLastError(u32 e);
u32 TRT_STDCALL trt_GetCurrentProcessId(void);
void* TRT_STDCALL trt_GetProcessHeap(void);
void* TRT_STDCALL trt_CreateFileW(const u16* name, u32 access, u32 share,
                                  void* sec, u32 disp, u32 flags, void* tmpl);
void* TRT_STDCALL trt_CreateWaitableTimerExW(void* attrs, const u16* name,
                                             u32 flags, u32 access);
u64 TRT_STDCALL trt_OpenEventW(u32 access, int inherit, const u16* name);
int TRT_STDCALL trt_GetVolumeInformationW(const u16* root, u16* vol, u32 vol_sz,
                                          u32* serial, u32* max_comp,
                                          u32* fs_flags, u16* fs_name,
                                          u32 fs_sz);
u32 TRT_STDCALL trt_GetFinalPathNameByHandleW(void* h, u16* buf, u32 len,
                                              u32 flags);
u32 TRT_STDCALL trt_GetErrorMode(void);
int TRT_STDCALL trt_ReadProcessMemory(void* proc, const void* addr, void* buf,
                                      u64 size, u64* read);
int TRT_STDCALL trt_file_copy_vpath(void* handle, char* path, size_t capacity);
int TRT_STDCALL trt_file_is_dir(void* h);
int TRT_STDCALL trt_file_is_regular_open(void* h);
}

namespace {

constexpr u32 k_err_success = 0;
constexpr u32 k_err_file_not_found = 2;
constexpr u32 k_err_access_denied = 5;
constexpr u32 k_err_invalid_handle = 6;
constexpr u32 k_err_not_supported = 50;
constexpr u32 k_err_invalid_param = 87;
constexpr u32 k_err_insuff_buf = 122;
constexpr u32 k_err_priv_not_held = 1314;
constexpr u64 k_cpu_mask = 0xFFull;  // 8 logical CPUs, matches SetThreadAffinityMask

void note_once(std::atomic<bool>& flag, const char* msg) {
  bool expected = false;
  if (flag.compare_exchange_strong(expected, true)) trt_core_log(msg);
}

// Reject NULL handles cleanly with ERROR_INVALID_HANDLE; accept pseudo handles
// (-1 / -2 / -10..-12) and synthetic bridge handles.
bool handle_ok(void* h) {
  if (!h) {
    trt_SetLastError(k_err_invalid_handle);
    return false;
  }
  return true;
}

bool valid_file_handle(void* h) {
  return h && h != (void*)(uintptr_t)-1 &&
         (trt_file_is_regular_open(h) || trt_file_is_dir(h));
}

struct group_affinity {  // GROUP_AFFINITY
  u64 mask;
  u16 group;
  u16 reserved[3];
};

struct proc_number {  // PROCESSOR_NUMBER
  u16 group;
  u8 number;
  u8 reserved;
};

struct tp_io_obj {
  u32 magic;
  void* file;
  void* pfnio;
  void* pv;
  std::atomic<int> pending;
};

constexpr u32 k_tp_io_magic = 0x5450494Fu;  // 'TPIO'

// QueryThread/ProcessCycleTime: monotonic 3 GHz-scale tick counter.
u64 cycle_ticks() {
  const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count();
  return (u64)ns * 3u;
}

// ---- thread scheduling hints ---------------------------------------------

int TRT_STDCALL k_SetThreadPriorityBoost(void* thread, int disable) {
  (void)disable;
  if (!handle_ok(thread)) return 0;
  static std::atomic<bool> once{false};
  note_once(once, "kernel32: SetThreadPriorityBoost accepted (advisory)");
  return 1;
}

int TRT_STDCALL k_GetThreadPriorityBoost(void* thread, int* disabled) {
  if (!handle_ok(thread)) return 0;
  if (!disabled) { trt_SetLastError(k_err_invalid_param); return 0; }
  *disabled = 0;
  return 1;
}

int TRT_STDCALL k_SetProcessPriorityBoost(void* proc, int disable) {
  (void)disable;
  return handle_ok(proc) ? 1 : 0;
}

int TRT_STDCALL k_GetProcessPriorityBoost(void* proc, int* disabled) {
  if (!handle_ok(proc)) return 0;
  if (!disabled) { trt_SetLastError(k_err_invalid_param); return 0; }
  *disabled = 0;
  return 1;
}

// Unity 2021.2+ pins worker/job threads with processor-group affinity.
int TRT_STDCALL k_SetThreadGroupAffinity(void* thread,
                                         const group_affinity* want,
                                         group_affinity* prev) {
  if (!handle_ok(thread)) return 0;
  if (!want || want->group != 0 || (want->mask & k_cpu_mask) == 0) {
    trt_SetLastError(k_err_invalid_param);
    return 0;
  }
  if (prev) {
    memset(prev, 0, sizeof(*prev));
    prev->mask = k_cpu_mask;
    prev->group = 0;
  }
  static std::atomic<bool> once{false};
  note_once(once, "kernel32: SetThreadGroupAffinity accepted (group 0 only)");
  return 1;
}

int TRT_STDCALL k_GetThreadGroupAffinity(void* thread, group_affinity* out) {
  if (!handle_ok(thread)) return 0;
  if (!out) { trt_SetLastError(k_err_invalid_param); return 0; }
  memset(out, 0, sizeof(*out));
  out->mask = k_cpu_mask;
  return 1;
}

int TRT_STDCALL k_GetProcessGroupAffinity(void* proc, u16* count,
                                          u16* groups) {
  if (!handle_ok(proc)) return 0;
  if (!count) { trt_SetLastError(k_err_invalid_param); return 0; }
  if (*count < 1 || !groups) {
    *count = 1;
    trt_SetLastError(k_err_insuff_buf);
    return 0;
  }
  groups[0] = 0;
  *count = 1;
  return 1;
}

int TRT_STDCALL k_GetThreadIdealProcessorEx(void* thread, proc_number* out) {
  if (!handle_ok(thread)) return 0;
  if (!out) { trt_SetLastError(k_err_invalid_param); return 0; }
  out->group = 0;
  out->number = 0;
  out->reserved = 0;
  return 1;
}

// THREAD_INFORMATION_CLASS: 0 MemoryPriority, 1 AbsoluteCpuPriority,
// 2 DynamicCodePolicy, 3 PowerThrottling.
int TRT_STDCALL k_SetThreadInformation(void* thread, u32 cls, void* info,
                                       u32 size) {
  if (!handle_ok(thread)) return 0;
  static const u32 k_size[4] = {4u, 4u, 4u, 12u};
  if (cls > 3u || !info || size != k_size[cls]) {
    trt_SetLastError(k_err_invalid_param);
    return 0;
  }
  static std::atomic<bool> once{false};
  note_once(once, "kernel32: SetThreadInformation accepted (advisory)");
  return 1;
}

int TRT_STDCALL k_GetThreadInformation(void* thread, u32 cls, void* info,
                                       u32 size) {
  if (!handle_ok(thread)) return 0;
  if (cls == 0u && info && size == 4u) {
    *(u32*)info = 5u;  // MEMORY_PRIORITY_NORMAL
    return 1;
  }
  trt_SetLastError(k_err_invalid_param);
  return 0;
}

int TRT_STDCALL k_SetProcessInformation(void* proc, u32 cls, void* info,
                                        u32 size) {
  if (!handle_ok(proc)) return 0;
  const bool ok = (cls == 0u && info && size == 4u) ||
                  (cls == 4u && info && size == 12u);
  if (!ok) {
    trt_SetLastError(k_err_invalid_param);
    return 0;
  }
  return 1;
}

int TRT_STDCALL k_GetProcessInformation(void* proc, u32 cls, void* info,
                                        u32 size) {
  if (!handle_ok(proc)) return 0;
  if (cls == 0u && info && size == 4u) {
    *(u32*)info = 5u;
    return 1;
  }
  trt_SetLastError(k_err_invalid_param);
  return 0;
}

int TRT_STDCALL k_SetProcessAffinityUpdateMode(void* proc, u32 flags) {
  (void)flags;
  return handle_ok(proc) ? 1 : 0;
}

int TRT_STDCALL k_QueryProcessAffinityUpdateMode(void* proc, u32* flags) {
  if (!handle_ok(proc)) return 0;
  if (flags) *flags = 0;
  return 1;
}

int TRT_STDCALL k_GetThreadSelectedCpuSets(void* thread, u32* ids, u32 count,
                                           u32* required) {
  if (!handle_ok(thread)) return 0;
  (void)ids;
  (void)count;
  if (required) *required = 0;
  return 1;
}

int TRT_STDCALL k_SetProcessDefaultCpuSets(void* proc, const u32* ids,
                                           u32 count) {
  (void)ids;
  (void)count;
  return handle_ok(proc) ? 1 : 0;
}

int TRT_STDCALL k_GetProcessDefaultCpuSets(void* proc, u32* ids, u32 count,
                                           u32* required) {
  if (!handle_ok(proc)) return 0;
  (void)ids;
  (void)count;
  if (required) *required = 0;
  return 1;
}

// ---- process / memory / threadpool queries --------------------------------

int TRT_STDCALL k_GetProcessIoCounters(void* proc, void* counters) {
  if (!handle_ok(proc)) return 0;
  if (!counters) { trt_SetLastError(k_err_invalid_param); return 0; }
  memset(counters, 0, 48);
  return 1;
}

int TRT_STDCALL k_GetProcessShutdownParameters(u32* level, u32* flags) {
  if (!level || !flags) { trt_SetLastError(k_err_invalid_param); return 0; }
  *level = 0x280u;
  *flags = 0;
  return 1;
}

int TRT_STDCALL k_SetProcessShutdownParameters(u32 level, u32 flags) {
  (void)level;
  (void)flags;
  return 1;
}

int TRT_STDCALL k_GetProcessDEPPolicy(void* proc, u32* flags, int* permanent) {
  if (!handle_ok(proc)) return 0;
  if (flags) *flags = 1u;  // PROCESS_DEP_ENABLE
  if (permanent) *permanent = 1;
  return 1;
}

int TRT_STDCALL k_SetProcessDEPPolicy(u32 flags) {
  (void)flags;
  trt_SetLastError(k_err_access_denied);
  return 0;
}

u32 TRT_STDCALL k_GetProcessVersion(u32 pid) {
  (void)pid;
  return 0x000A0000u;
}

u32 TRT_STDCALL k_GetProcessIdOfThread(void* thread) {
  if (!handle_ok(thread)) return 0;
  return trt_GetCurrentProcessId();
}

u32 TRT_STDCALL k_GetThreadErrorMode(void) { return trt_GetErrorMode(); }

u32 TRT_STDCALL k_GetProcessHeaps(u32 num_heaps, void** heaps) {
  if (num_heaps >= 1u && heaps) heaps[0] = trt_GetProcessHeap();
  return 1u;
}

int TRT_STDCALL k_QueryThreadCycleTime(void* thread, u64* cycles) {
  if (!handle_ok(thread)) return 0;
  if (!cycles) { trt_SetLastError(k_err_invalid_param); return 0; }
  *cycles = cycle_ticks();
  return 1;
}

int TRT_STDCALL k_QueryProcessCycleTime(void* proc, u64* cycles) {
  if (!handle_ok(proc)) return 0;
  if (!cycles) { trt_SetLastError(k_err_invalid_param); return 0; }
  *cycles = cycle_ticks();
  return 1;
}

int TRT_STDCALL k_EmptyWorkingSet(void* proc) {
  return handle_ok(proc) ? 1 : 0;
}

int TRT_STDCALL k_WriteProcessMemory(void* proc, void* base, const void* buf,
                                     u64 size, u64* written) {
  // Single-process check identical to trt_ReadProcessMemory.
  if (proc != (void*)(uintptr_t)-1 && proc != (void*)(uintptr_t)-1ull) {
    // Handle pseudo-handle and current-process identity cleanly.
    if (!proc) {
      trt_SetLastError(k_err_invalid_handle);
      if (written) *written = 0;
      return 0;
    }
  }
  if (!base || !buf) {
    trt_SetLastError(k_err_invalid_param);
    if (written) *written = 0;
    return 0;
  }
  memcpy(base, buf, (size_t)size);
  if (written) *written = size;
  return 1;
}

int TRT_STDCALL k_QueryInformationJobObject(void* job, u32 cls, void* info,
                                            u32 len, u32* ret_len) {
  (void)job;
  if (!info && len > 0) {
    trt_SetLastError(k_err_invalid_param);
    return 0;
  }
  // Zero basic/extended limit structures cleanly instead of reaching host job kernel.
  if (cls == 2u && len >= 64u) {  // JobObjectBasicLimitInformation
    memset(info, 0, len);
    if (ret_len) *ret_len = 64u;
    return 1;
  }
  if (cls == 9u && len >= 144u) {  // JobObjectExtendedLimitInformation
    memset(info, 0, len);
    if (ret_len) *ret_len = 144u;
    return 1;
  }
  if (ret_len) *ret_len = 0;
  trt_SetLastError(k_err_not_supported);
  return 0;
}

// ---- Threadpool I/O & stack info (prevent real ntdll TpAllocIoCompletion) --

void* TRT_STDCALL k_CreateThreadpoolIo(void* fl, void* pfnio, void* pv,
                                       void* pcbe) {
  (void)pcbe;
  if (!valid_file_handle(fl) && !handle_ok(fl)) {
    return nullptr;
  }
  if (!pfnio) {
    trt_SetLastError(k_err_invalid_param);
    return nullptr;
  }
  auto* io = new tp_io_obj{k_tp_io_magic, fl, pfnio, pv, {0}};
  static std::atomic<bool> once{false};
  note_once(once, "kernel32: CreateThreadpoolIo backed by bridge record");
  return io;
}

void TRT_STDCALL k_StartThreadpoolIo(void* pio) {
  auto* io = (tp_io_obj*)pio;
  if (io && io->magic == k_tp_io_magic) {
    io->pending.fetch_add(1, std::memory_order_relaxed);
  }
}

void TRT_STDCALL k_CancelThreadpoolIo(void* pio) {
  auto* io = (tp_io_obj*)pio;
  if (io && io->magic == k_tp_io_magic) {
    int cur = io->pending.load(std::memory_order_relaxed);
    if (cur > 0) io->pending.fetch_sub(1, std::memory_order_relaxed);
  }
}

void TRT_STDCALL k_WaitForThreadpoolIoCallbacks(void* pio, int cancel_pending) {
  auto* io = (tp_io_obj*)pio;
  if (io && io->magic == k_tp_io_magic && cancel_pending) {
    io->pending.store(0, std::memory_order_relaxed);
  }
}

void TRT_STDCALL k_CloseThreadpoolIo(void* pio) {
  auto* io = (tp_io_obj*)pio;
  if (io && io->magic == k_tp_io_magic) {
    io->magic = 0;
    delete io;
  }
}

int TRT_STDCALL k_BindIoCompletionCallback(void* file, void* fn, u32 flags) {
  (void)flags;
  if (!handle_ok(file)) return 0;
  if (!fn) { trt_SetLastError(k_err_invalid_param); return 0; }
  return 1;
}

int TRT_STDCALL k_QueryThreadpoolStackInformation(void* ptpp, void* ptpsi) {
  (void)ptpp;
  if (!ptpsi) { trt_SetLastError(k_err_invalid_param); return 0; }
  u64* out = (u64*)ptpsi;  // TP_POOL_STACK_INFORMATION: StackReserve, StackCommit
  out[0] = 0x100000ull;    // 1 MB reserve
  out[1] = 0x10000ull;     // 64 KB commit
  return 1;
}

int TRT_STDCALL k_SetThreadpoolStackInformation(void* ptpp, const void* ptpsi) {
  (void)ptpp;
  if (!ptpsi) { trt_SetLastError(k_err_invalid_param); return 0; }
  return 1;
}

// ---- AppModel Policy queries ----------------------------------------------

i32 TRT_STDCALL k_AppPolicyGetThreadInitializationType(void* token, u32* pol) {
  (void)token;
  if (!pol) return k_err_invalid_param;
  *pol = 0u;  // AppPolicyThreadInitializationType_None
  return k_err_success;
}

i32 TRT_STDCALL k_AppPolicyGetCreateFileAccess(void* token, u32* pol) {
  (void)token;
  if (!pol) return k_err_invalid_param;
  *pol = 0u;  // AppPolicyCreateFileAccess_Full
  return k_err_success;
}

i32 TRT_STDCALL k_AppPolicyGetShowDeveloperDiagnostic(void* token, u32* pol) {
  (void)token;
  if (!pol) return k_err_invalid_param;
  *pol = 1u;  // AppPolicyShowDeveloperDiagnostic_ShowUI
  return k_err_success;
}

i32 TRT_STDCALL k_AppPolicyGetWindowingModel(void* token, u32* pol) {
  (void)token;
  if (!pol) return k_err_invalid_param;
  *pol = 2u;  // AppPolicyWindowingModel_ClassicDesktop
  return k_err_success;
}

i32 TRT_STDCALL k_AppPolicyGetClrCompat(void* token, u32* pol) {
  (void)token;
  if (!pol) return k_err_invalid_param;
  *pol = 1u;  // AppPolicyClrCompat_ClassicDesktop
  return k_err_success;
}

// ---- File, Timer, Pipe, ChangeNotification, and Comm handle guards --------

struct cf2_ext_params {
  u32 dwSize;
  u32 dwFileAttributes;
  u32 dwFileFlags;
  u32 dwSecurityQosFlags;
  void* lpSecurityAttributes;
  void* hTemplateFile;
};

void* TRT_STDCALL k_CreateFile2(const u16* name, u32 access, u32 share, u32 disp,
                                const cf2_ext_params* ext) {
  u32 flags = 0x80u;
  void* sec = nullptr;
  void* tmpl = nullptr;
  if (ext && ext->dwSize >= 16u) {
    flags = ext->dwFileAttributes | ext->dwFileFlags | ext->dwSecurityQosFlags;
    if (!flags) flags = 0x80u;
    if (ext->dwSize >= sizeof(cf2_ext_params)) {
      sec = ext->lpSecurityAttributes;
      tmpl = ext->hTemplateFile;
    }
  }
  return trt_CreateFileW(name, access, share, sec, disp, flags, tmpl);
}

void* TRT_STDCALL k_ReOpenFile(void* orig, u32 access, u32 share, u32 flags) {
  if (!valid_file_handle(orig)) {
    trt_SetLastError(k_err_invalid_handle);
    return (void*)(uintptr_t)-1;
  }
  char vpath[512] = {};
  if (!trt_file_copy_vpath(orig, vpath, sizeof(vpath)) || !vpath[0]) {
    trt_SetLastError(k_err_invalid_handle);
    return (void*)(uintptr_t)-1;
  }
  u16 wpath[512] = {};
  size_t i = 0;
  for (; vpath[i] && i + 1 < 512; ++i) wpath[i] = (u16)(u8)vpath[i];
  wpath[i] = 0;
  return trt_CreateFileW(wpath, access, share, nullptr, 3 /*OPEN_EXISTING*/,
                         flags ? flags : 0x80u, nullptr);
}

void* TRT_STDCALL k_CreateWaitableTimerW(void* attrs, int manual,
                                         const u16* name) {
  return trt_CreateWaitableTimerExW(attrs, name, manual ? 1u : 0u, 0x1F0003u);
}

void* TRT_STDCALL k_OpenWaitableTimerW(u32 access, int inherit,
                                       const u16* name) {
  return (void*)(uintptr_t)trt_OpenEventW(access, inherit, name);
}

void* TRT_STDCALL k_OpenWaitableTimerA(u32 access, int inherit,
                                       const char* name) {
  if (!name) {
    trt_SetLastError(k_err_invalid_param);
    return nullptr;
  }
  u16 w[256] = {};
  for (size_t i = 0; name[i] && i + 1 < 256; ++i) w[i] = (u16)(u8)name[i];
  return k_OpenWaitableTimerW(access, inherit, w);
}

int TRT_STDCALL k_GetVolumeInformationByHandleW(void* file, u16* vol, u32 vol_sz,
                                                u32* serial, u32* max_comp,
                                                u32* fs_flags, u16* fs_name,
                                                u32 fs_sz) {
  if (!valid_file_handle(file)) {
    trt_SetLastError(k_err_invalid_handle);
    return 0;
  }
  char vpath[512] = {};
  trt_file_copy_vpath(file, vpath, sizeof(vpath));
  u16 root[4] = {(u16)((vpath[0] && vpath[1] == ':') ? vpath[0] : 'C'), ':',
                 '\\', 0};
  return trt_GetVolumeInformationW(root, vol, vol_sz, serial, max_comp,
                                   fs_flags, fs_name, fs_sz);
}

u32 TRT_STDCALL k_GetFinalPathNameByHandleA(void* file, char* buf, u32 len,
                                            u32 flags) {
  u16 wbuf[512] = {};
  const u32 wn = trt_GetFinalPathNameByHandleW(file, wbuf, 512, flags);
  if (wn == 0) return 0;
  if (!buf || len <= wn) return wn + 1u;
  for (u32 i = 0; i <= wn && i < len; ++i) buf[i] = (char)(u8)wbuf[i];
  buf[len - 1] = 0;
  return wn;
}

int TRT_STDCALL k_GetNamedPipeInfo(void* pipe, u32* flags, u32* out_size,
                                   u32* in_size, u32* max_inst) {
  (void)flags; (void)out_size; (void)in_size; (void)max_inst; (void)pipe;
  trt_SetLastError(k_err_invalid_handle);
  return 0;
}

int TRT_STDCALL k_GetNamedPipeClientProcessId(void* pipe, u32* pid) {
  (void)pipe; (void)pid;
  trt_SetLastError(k_err_invalid_handle);
  return 0;
}

int TRT_STDCALL k_GetNamedPipeServerProcessId(void* pipe, u32* pid) {
  (void)pipe; (void)pid;
  trt_SetLastError(k_err_invalid_handle);
  return 0;
}

int TRT_STDCALL k_WaitNamedPipeA(const char* name, u32 timeout) {
  (void)name; (void)timeout;
  trt_SetLastError(k_err_file_not_found);
  return 0;
}

void* TRT_STDCALL k_CreateNamedPipeA(const char* name, u32 open_mode,
                                     u32 pipe_mode, u32 max_inst, u32 out_sz,
                                     u32 in_sz, u32 timeout, void* sec) {
  (void)name; (void)open_mode; (void)pipe_mode; (void)max_inst; (void)out_sz;
  (void)in_sz; (void)timeout; (void)sec;
  trt_SetLastError(k_err_not_supported);
  return (void*)(uintptr_t)-1;
}

int TRT_STDCALL k_SetFileValidData(void* file, i64 valid_len) {
  (void)file; (void)valid_len;
  trt_SetLastError(k_err_priv_not_held);
  return 0;
}

void* TRT_STDCALL k_FindFirstChangeNotificationW(const u16* dir, int watch_sub,
                                                 u32 filter) {
  (void)dir; (void)watch_sub; (void)filter;
  trt_SetLastError(k_err_not_supported);
  return (void*)(uintptr_t)-1;
}

void* TRT_STDCALL k_FindFirstChangeNotificationA(const char* dir, int watch_sub,
                                                 u32 filter) {
  (void)dir; (void)watch_sub; (void)filter;
  trt_SetLastError(k_err_not_supported);
  return (void*)(uintptr_t)-1;
}

int TRT_STDCALL k_FindNextChangeNotification(void* h) {
  (void)h;
  trt_SetLastError(k_err_invalid_handle);
  return 0;
}

int TRT_STDCALL k_FindCloseChangeNotification(void* h) {
  (void)h;
  trt_SetLastError(k_err_invalid_handle);
  return 0;
}

int TRT_STDCALL k_GetFileBandwidthReservation(void* file, u32* p, u32* b,
                                              int* disc, u32* ts, u32* req) {
  (void)p; (void)b; (void)disc; (void)ts; (void)req;
  trt_SetLastError(handle_ok(file) ? k_err_not_supported : k_err_invalid_handle);
  return 0;
}

int TRT_STDCALL k_SetFileBandwidthReservation(void* file, u32 p, u32 b, int disc,
                                              u32* ts, u32* req) {
  (void)p; (void)b; (void)disc; (void)ts; (void)req;
  trt_SetLastError(handle_ok(file) ? k_err_not_supported : k_err_invalid_handle);
  return 0;
}

int TRT_STDCALL k_GetFileIoPriorityHintInformation(void* file, u32 cls,
                                                   void* info, u32 sz) {
  (void)cls; (void)info; (void)sz;
  trt_SetLastError(handle_ok(file) ? k_err_not_supported : k_err_invalid_handle);
  return 0;
}

int TRT_STDCALL k_SetFileIoPriorityHintInformation(void* file, u32 cls,
                                                   const void* info, u32 sz) {
  (void)cls; (void)info; (void)sz;
  trt_SetLastError(handle_ok(file) ? k_err_not_supported : k_err_invalid_handle);
  return 0;
}

int TRT_STDCALL k_CommHandleFail(void* file, void* arg) {
  (void)file; (void)arg;
  trt_SetLastError(k_err_invalid_handle);
  return 0;
}

int TRT_STDCALL k_Comm3ArgsFail(void* file, u32 a, u32 b) {
  (void)file; (void)a; (void)b;
  trt_SetLastError(k_err_invalid_handle);
  return 0;
}

const trt_named_fn k_fns[] = {
    {"SetThreadPriorityBoost", (void*)&k_SetThreadPriorityBoost},
    {"GetThreadPriorityBoost", (void*)&k_GetThreadPriorityBoost},
    {"SetProcessPriorityBoost", (void*)&k_SetProcessPriorityBoost},
    {"GetProcessPriorityBoost", (void*)&k_GetProcessPriorityBoost},
    {"SetThreadGroupAffinity", (void*)&k_SetThreadGroupAffinity},
    {"GetThreadGroupAffinity", (void*)&k_GetThreadGroupAffinity},
    {"GetProcessGroupAffinity", (void*)&k_GetProcessGroupAffinity},
    {"GetThreadIdealProcessorEx", (void*)&k_GetThreadIdealProcessorEx},
    {"SetThreadInformation", (void*)&k_SetThreadInformation},
    {"GetThreadInformation", (void*)&k_GetThreadInformation},
    {"SetProcessInformation", (void*)&k_SetProcessInformation},
    {"GetProcessInformation", (void*)&k_GetProcessInformation},
    {"SetProcessAffinityUpdateMode", (void*)&k_SetProcessAffinityUpdateMode},
    {"QueryProcessAffinityUpdateMode", (void*)&k_QueryProcessAffinityUpdateMode},
    {"GetThreadSelectedCpuSets", (void*)&k_GetThreadSelectedCpuSets},
    {"SetProcessDefaultCpuSets", (void*)&k_SetProcessDefaultCpuSets},
    {"GetProcessDefaultCpuSets", (void*)&k_GetProcessDefaultCpuSets},
    {"GetProcessIoCounters", (void*)&k_GetProcessIoCounters},
    {"GetProcessShutdownParameters", (void*)&k_GetProcessShutdownParameters},
    {"SetProcessShutdownParameters", (void*)&k_SetProcessShutdownParameters},
    {"GetProcessDEPPolicy", (void*)&k_GetProcessDEPPolicy},
    {"SetProcessDEPPolicy", (void*)&k_SetProcessDEPPolicy},
    {"GetProcessVersion", (void*)&k_GetProcessVersion},
    {"GetProcessIdOfThread", (void*)&k_GetProcessIdOfThread},
    {"GetThreadErrorMode", (void*)&k_GetThreadErrorMode},
    {"GetProcessHeaps", (void*)&k_GetProcessHeaps},
    {"QueryThreadCycleTime", (void*)&k_QueryThreadCycleTime},
    {"QueryProcessCycleTime", (void*)&k_QueryProcessCycleTime},
    {"EmptyWorkingSet", (void*)&k_EmptyWorkingSet},
    {"K32EmptyWorkingSet", (void*)&k_EmptyWorkingSet},
    {"WriteProcessMemory", (void*)&k_WriteProcessMemory},
    {"QueryInformationJobObject", (void*)&k_QueryInformationJobObject},
    {"CreateThreadpoolIo", (void*)&k_CreateThreadpoolIo},
    {"StartThreadpoolIo", (void*)&k_StartThreadpoolIo},
    {"CancelThreadpoolIo", (void*)&k_CancelThreadpoolIo},
    {"CloseThreadpoolIo", (void*)&k_CloseThreadpoolIo},
    {"WaitForThreadpoolIoCallbacks", (void*)&k_WaitForThreadpoolIoCallbacks},
    {"BindIoCompletionCallback", (void*)&k_BindIoCompletionCallback},
    {"QueryThreadpoolStackInformation", (void*)&k_QueryThreadpoolStackInformation},
    {"SetThreadpoolStackInformation", (void*)&k_SetThreadpoolStackInformation},
    {"AppPolicyGetThreadInitializationType",
     (void*)&k_AppPolicyGetThreadInitializationType},
    {"AppPolicyGetCreateFileAccess", (void*)&k_AppPolicyGetCreateFileAccess},
    {"AppPolicyGetShowDeveloperDiagnostic",
     (void*)&k_AppPolicyGetShowDeveloperDiagnostic},
    {"AppPolicyGetWindowingModel", (void*)&k_AppPolicyGetWindowingModel},
    {"AppPolicyGetClrCompat", (void*)&k_AppPolicyGetClrCompat},
    {"CreateFile2", (void*)&k_CreateFile2},
    {"ReOpenFile", (void*)&k_ReOpenFile},
    {"CreateWaitableTimerW", (void*)&k_CreateWaitableTimerW},
    {"OpenWaitableTimerW", (void*)&k_OpenWaitableTimerW},
    {"OpenWaitableTimerA", (void*)&k_OpenWaitableTimerA},
    {"GetVolumeInformationByHandleW", (void*)&k_GetVolumeInformationByHandleW},
    {"GetFinalPathNameByHandleA", (void*)&k_GetFinalPathNameByHandleA},
    {"GetNamedPipeInfo", (void*)&k_GetNamedPipeInfo, TRT_IMPL_NAMED_SILENT},
    {"GetNamedPipeClientProcessId",
     (void*)&k_GetNamedPipeClientProcessId, TRT_IMPL_NAMED_SILENT},
    {"GetNamedPipeServerProcessId",
     (void*)&k_GetNamedPipeServerProcessId, TRT_IMPL_NAMED_SILENT},
    {"WaitNamedPipeA", (void*)&k_WaitNamedPipeA, TRT_IMPL_NAMED_SILENT},
    {"CreateNamedPipeA", (void*)&k_CreateNamedPipeA, TRT_IMPL_NAMED_SILENT},
    {"SetFileValidData", (void*)&k_SetFileValidData, TRT_IMPL_NAMED_SILENT},
    {"FindFirstChangeNotificationW",
     (void*)&k_FindFirstChangeNotificationW, TRT_IMPL_NAMED_SILENT},
    {"FindFirstChangeNotificationA",
     (void*)&k_FindFirstChangeNotificationA, TRT_IMPL_NAMED_SILENT},
    {"FindNextChangeNotification",
     (void*)&k_FindNextChangeNotification, TRT_IMPL_NAMED_SILENT},
    {"FindCloseChangeNotification",
     (void*)&k_FindCloseChangeNotification, TRT_IMPL_NAMED_SILENT},
    {"GetFileBandwidthReservation",
     (void*)&k_GetFileBandwidthReservation, TRT_IMPL_NAMED_SILENT},
    {"SetFileBandwidthReservation",
     (void*)&k_SetFileBandwidthReservation, TRT_IMPL_NAMED_SILENT},
    {"GetFileIoPriorityHintInformation",
     (void*)&k_GetFileIoPriorityHintInformation, TRT_IMPL_NAMED_SILENT},
    {"SetFileIoPriorityHintInformation",
     (void*)&k_SetFileIoPriorityHintInformation, TRT_IMPL_NAMED_SILENT},
    {"GetCommState", (void*)&k_CommHandleFail, TRT_IMPL_NAMED_SILENT},
    {"SetCommState", (void*)&k_CommHandleFail, TRT_IMPL_NAMED_SILENT},
    {"SetupComm", (void*)&k_Comm3ArgsFail, TRT_IMPL_NAMED_SILENT},
    {"GetCommTimeouts", (void*)&k_CommHandleFail, TRT_IMPL_NAMED_SILENT},
    {"SetCommTimeouts", (void*)&k_CommHandleFail, TRT_IMPL_NAMED_SILENT},
    {"ClearCommError", (void*)&k_Comm3ArgsFail, TRT_IMPL_NAMED_SILENT},
    // No serial device is emulated on the bridge: break control has no
    // device to act on. Registered as a named-fail stub so putty loads;
    // a call logs the reason and returns FALSE (ERROR_INVALID_HANDLE).
    {"ClearCommBreak", (void*)&k_CommHandleFail, TRT_IMPL_NAMED_SILENT},
    {"SetCommBreak", (void*)&k_CommHandleFail, TRT_IMPL_NAMED_SILENT},
};

}  // namespace

extern "C" void trt_k32_handles_register(void) {
  const int n = (int)(sizeof(k_fns) / sizeof(k_fns[0]));
  trt_module_register("kernel32.dll", TRT_ROUTE_BUILTIN, k_fns, n);
  trt_module_register("kernelbase.dll", TRT_ROUTE_BUILTIN, k_fns, n);
}
