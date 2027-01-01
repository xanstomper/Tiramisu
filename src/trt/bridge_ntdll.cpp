// tiramisu/src/trt/bridge_ntdll.cpp
// Minimal honest ntdll.dll surface: Rtl unwind/status/version, file query/write,
// and ETW provider no-ops. api-ms-win-eventing-provider-* and
// api-ms-win-core-rtlsupport-* route here via apiset.cpp.
#include "bridge_ntdll.h"
#include "images.h"
#include "thunk.h"
#include "images.h"
#include "pe_exports.h"
#include "apiset.h"

#include <mutex>
#include <new>
#include <string>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <unistd.h>
#endif
#include <thread>
#include <atomic>  // .242 DIAG: NTALLOC counters
#include <unordered_set>
#include <unordered_map>
#include <vector>
#include <condition_variable>
#include <chrono>
#include <deque>
#include <memory>

extern "C" {

// Reuse existing Rtl/memory implementations from bridge_kernel32 / bridge_mem.
void* TRT_STDCALL trt_RtlCaptureContext(void* ctx);
void TRT_STDCALL trt_RtlRestoreContext(void* ctx, void* exrec);
i32 TRT_STDCALL trt_NtContinue(void* ctx, u8 raise_alert);
void TRT_STDCALL trt_RtlRaiseException(void* record);
void* TRT_STDCALL trt_RtlLookupFunctionEntry(u64 ctrlpc, u64* base_out,
                                             void* history);
u64 TRT_STDCALL trt_RtlVirtualUnwind(u32 handler_type, u64 image_base,
                                     u64 ctrl_pc, void* fn_entry, void* ctx,
                                     void** handler_data, u64* establisher,
                                     void* ctx_ptrs);
void* TRT_STDCALL trt_RtlPcToFileHeader(u64 pc, u64* base_out);
u8 TRT_STDCALL trt_RtlAddFunctionTable(void* fn_table, u32 entry_count,
                                       u64 base_addr);
u8 TRT_STDCALL trt_RtlDeleteFunctionTable(void* fn_table);
void TRT_STDCALL trt_RtlUnwindEx(u64 target, u64 target_ip, void* exrec,
                                 u64 retval, void* ctx, void* history);
void TRT_STDCALL trt_RtlUnwind(u64 target, u64 target_ip, void* exrec,
                               u64 retval);
void* TRT_STDCALL trt_VirtualAlloc2(void* proc, void* base_addr, u64 size,
                                    u32 type, u32 prot, void* ext_params,
                                    u32 param_count);
int TRT_STDCALL trt_VirtualFree(void* addr, u64 bytes, u32 type);
int TRT_STDCALL trt_VirtualProtect(void* addr, u64 bytes, u32 prot, u32* old_prot);
u64 TRT_STDCALL trt_VirtualQuery(const void* addr, void* mbi_out, u64 len);
u32 TRT_STDCALL trt_GetLastError(void);
void TRT_STDCALL trt_SetLastError(u32 e);
void* TRT_STDCALL trt_GetProcAddress(void* handle, const char* name);
int TRT_STDCALL trt_MultiByteToWideChar(u32 cp, u32 flags, const char* src,
                                        i32 src_len, u16* dst, i32 dst_len);
int TRT_STDCALL trt_WideCharToMultiByte(u32 cp, u32 flags, const u16* src,
                                        i32 src_len, char* dst, i32 dst_len,
                                        const char* defchar, void* used_def);

FILE* trt_file_os(void* h);
const char* trt_file_vpath(void* h);
int trt_file_copy_vpath(void* h, char* path, size_t capacity);
u32 TRT_STDCALL trt_GetFileAttributesW(const u16* path);
u32 trt_file_query_directory(void* handle, void* buffer, u32 length,
                              u32 info_class, bool single, const u16* mask,
                              u32 mask_length, bool restart, u32* written);
int TRT_STDCALL trt_CloseHandle(void* h);
int TRT_STDCALL trt_VerifyVersionInfoW(void* vi, u32 type_mask, u64 cond_mask);
u64 TRT_STDCALL trt_VerSetConditionMask(u64 mask, u32 type_mask, u8 cond);

// Cross-bridge sync/exit primitives (defined in bridge_thread.cpp /
// bridge_kernel32.cpp). The Nt* wrappers route onto exactly these so guest
// events and waits are the SAME objects kernel32 hands out.
u64 TRT_STDCALL trt_CreateEventW(void* attrs, bool manual, bool initial,
                                  const u16* name);
int TRT_STDCALL trt_SetEvent(u64 handle);
int TRT_STDCALL trt_ResetEvent(u64 handle);
u32 TRT_STDCALL trt_WaitForSingleObjectEx(u64 handle, u32 ms, int alertable);
void TRT_STDCALL trt_ExitProcess(u32 code);
int TRT_STDCALL trt_TerminateProcess(void* proc, u32 code);
void* TRT_STDCALL trt_CreateFileW(const u16* name, u32 access, u32 share,
                                  void* sa, u32 disposition, u32 flags,
                                  void* tmpl);
u64 TRT_STDCALL trt_OpenEventW(u32 access, int inherit, const u16* name);
int TRT_STDCALL trt_PulseEvent(u64 handle);
u64 TRT_STDCALL trt_CreateMutexW(void* attrs, bool initial_owner, const u16* name);
u64 TRT_STDCALL trt_OpenMutexW(u32 access, int inherit, const u16* name);
int TRT_STDCALL trt_ReleaseMutex(u64 handle);
u64 TRT_STDCALL trt_CreateSemaphoreW(void* attrs, u32 initial, u32 maximum, const u16* name);
u64 TRT_STDCALL trt_OpenSemaphoreW(u32 access, int inherit, const u16* name);
int TRT_STDCALL trt_ReleaseSemaphore(u64 handle, u32 count, u32* previous);
u32 TRT_STDCALL trt_WaitForMultipleObjectsEx(u32 count, const u64* handles, int wait_all, u32 ms, int alertable);
u32 TRT_STDCALL trt_SleepEx(u32 ms, int alertable);
int TRT_STDCALL trt_SwitchToThread(void);
int TRT_STDCALL trt_QueryPerformanceCounter(i64* out);
int TRT_STDCALL trt_QueryPerformanceFrequency(i64* out);
u32 TRT_STDCALL trt_GetCurrentProcessId(void);
u32 TRT_STDCALL trt_GetCurrentThreadId(void);
void TRT_STDCALL trt_InitializeSRWLock(void* srw);
void* TRT_STDCALL trt_TryAcquireSRWLockExclusive(void* srw);
void* TRT_STDCALL trt_AcquireSRWLockExclusive(void* srw);
void* TRT_STDCALL trt_ReleaseSRWLockExclusive(void* srw);
int TRT_STDCALL trt_TryAcquireSRWLockShared(void* srw);
void* TRT_STDCALL trt_AcquireSRWLockShared(void* srw);
void* TRT_STDCALL trt_ReleaseSRWLockShared(void* srw);
void TRT_STDCALL trt_InitializeConditionVariable(void* cv);
int TRT_STDCALL trt_SleepConditionVariableSRW(void* cv, void* srw, u32 ms, u32 flags);
int TRT_STDCALL trt_SleepConditionVariableCS(void* cv, void* cs, u32 ms);
void TRT_STDCALL trt_WakeConditionVariable(void* cv);
void TRT_STDCALL trt_WakeAllConditionVariable(void* cv);
int TRT_STDCALL trt_InitializeCriticalSection(void* cs);
int TRT_STDCALL trt_InitializeCriticalSectionAndSpinCount2(void* cs, u32 spin);
int TRT_STDCALL trt_TryEnterCriticalSection(void* cs);
int TRT_STDCALL trt_EnterCriticalSection(void* cs);
int TRT_STDCALL trt_LeaveCriticalSection(void* cs);
int TRT_STDCALL trt_DeleteCriticalSection(void* cs);
u64 TRT_STDCALL trt_CreateFileMappingW(u64 hfile, void* attrs, u32 protect, u32 max_high, u32 max_low, const u16* name);
u64 TRT_STDCALL trt_OpenFileMappingW(u32 access, int inherit, const u16* name);
void* TRT_STDCALL trt_MapViewOfFileEx(u64 h, u32 access, u32 off_high, u32 off_low, u64 bytes, void* base_addr);
int TRT_STDCALL trt_FlushViewOfFile(void* view, u64 bytes);
int TRT_STDCALL trt_UnmapViewOfFile(void* view);
void* TRT_STDCALL trt_GetProcessHeap(void);
void* TRT_STDCALL trt_HeapCreate(u32 flags, u64 init, u64 max);
void* TRT_STDCALL trt_HeapAlloc(void* heap, u32 flags, u64 bytes);
int TRT_STDCALL trt_HeapFree(void* heap, u32 flags, void* p);
void* TRT_STDCALL trt_HeapReAlloc(void* heap, u32 flags, void* p, u64 bytes);
u64 TRT_STDCALL trt_HeapSize(void* heap, u32 flags, void* p);

u32 trt_ntstatus_to_dos_error(u32 status) {
  switch (status) {
    case 0x00000000u: return 0;     // ERROR_SUCCESS
    case 0x00000080u: return 735;   // ERROR_ABANDONED_WAIT_0
    case 0x00000101u: return 258;   // STATUS_ALERTED -> WAIT_TIMEOUT
    case 0x00000102u: return 1460;  // STATUS_TIMEOUT -> ERROR_TIMEOUT
    case 0x00000103u: return 997;   // ERROR_IO_PENDING
    case 0xC0000001u: return 31;    // STATUS_UNSUCCESSFUL -> ERROR_GEN_FAILURE
    case 0xC0000004u: return 24;    // STATUS_INFO_LENGTH_MISMATCH -> ERROR_BAD_LENGTH
    case 0xC0000023u: return 122;   // STATUS_BUFFER_TOO_SMALL -> ERROR_INSUFFICIENT_BUFFER
    case 0xC0000046u: return 288;   // STATUS_MUTANT_NOT_OWNED -> ERROR_NOT_OWNER
    case 0xC0000047u: return 298;   // STATUS_SEMAPHORE_LIMIT_EXCEEDED -> ERROR_TOO_MANY_POSTS
    case 0xC0000002u: return 50;    // ERROR_NOT_SUPPORTED
    case 0xC0000008u: return 6;     // ERROR_INVALID_HANDLE
    case 0xC000000Du: return 87;    // ERROR_INVALID_PARAMETER
    case 0xC000000Fu: return 2;     // ERROR_FILE_NOT_FOUND
    case 0xC0000011u: return 38;    // ERROR_HANDLE_EOF
    case 0xC0000017u: return 8;     // ERROR_NOT_ENOUGH_MEMORY
    case 0xC0000022u: return 5;     // ERROR_ACCESS_DENIED
    case 0xC0000034u: return 2;     // ERROR_FILE_NOT_FOUND
    case 0xC0000035u: return 80;    // ERROR_FILE_EXISTS
    case 0xC000009Au: return 8;     // ERROR_NOT_ENOUGH_MEMORY
    case 0xC00000BAu: return 5;     // ERROR_ACCESS_DENIED (is directory)
    case 0xC00000BBu: return 50;    // ERROR_NOT_SUPPORTED
    case 0xC0000120u: return 995;   // ERROR_OPERATION_ABORTED
    case 0xC000007Au: return 127;   // ERROR_PROC_NOT_FOUND
    case 0xC0000135u: return 126;   // ERROR_MOD_NOT_FOUND
    case 0xC0000138u:
    case 0xC0000139u: return 127;   // ERROR_PROC_NOT_FOUND
    case 0x80000005u: return 234;   // ERROR_MORE_DATA
    case 0xC000014Bu: return 109;   // STATUS_PIPE_BROKEN -> ERROR_BROKEN_PIPE
    case 0xC00000B0u: return 233;   // STATUS_PIPE_DISCONNECTED
    case 0xC00000D9u: return 232;   // STATUS_PIPE_EMPTY -> ERROR_NO_DATA
    case 0xC00000ACu: return 231;   // STATUS_PIPE_NOT_AVAILABLE -> ERROR_PIPE_BUSY
    case 0x80000006u: return 18;    // ERROR_NO_MORE_FILES
    case 0x8000001Au: return 259;   // ERROR_NO_MORE_ITEMS
    default:
      if ((status & 0xFFFF0000u) == 0x80070000u) return status & 0xFFFFu;
      return 317;                   // ERROR_MR_MID_NOT_FOUND
  }
}

namespace {

constexpr u32 k_status_ok = 0x00000000u;
std::atomic<unsigned> g_ldr_successes{0};
constexpr u32 k_status_not_implemented = 0xC0000002u;
constexpr u32 k_status_invalid_handle = 0xC0000008u;
constexpr u32 k_status_invalid_parameter = 0xC000000Du;
constexpr u32 k_status_end_of_file = 0xC0000011u;
constexpr u32 k_status_timeout = 0x00000102u;
constexpr u32 k_status_object_name_not_found = 0xC000000Fu;
constexpr u32 k_status_object_path_not_found = 0xC000003Au;
constexpr u32 k_status_object_name_invalid = 0xC0000033u;
constexpr u32 k_status_name_collision = 0xC0000035u;
constexpr u32 k_status_sharing_violation = 0xC0000068u;
constexpr u32 k_status_write_protect = 0xC00000A2u;
constexpr u32 k_status_buffer_overflow = 0x80000005u;

u32 TRT_GUEST_ABI nt_RtlNtStatusToDosError(u32 status) {
  return trt_ntstatus_to_dos_error(status);
}

u32 TRT_GUEST_ABI nt_RtlGetVersion(void* lpvi) {
  if (!lpvi) return k_status_invalid_parameter;
  u32* d = (u32*)lpvi;
  const u32 sz = d[0];
  if (sz < 20) return k_status_invalid_parameter;
  memset(d + 1, 0, sz - 4);
  d[1] = 10;     // dwMajorVersion
  d[2] = 0;      // dwMinorVersion
  d[3] = 19045;  // dwBuildNumber (Win10 / Xbox Series shell era)
  d[4] = 2;      // VER_PLATFORM_WIN32_NT
  if (sz >= 284) {
    u8* b = (u8*)lpvi;
    b[282] = 1;  // wProductType = VER_NT_WORKSTATION
  }
  return k_status_ok;
}

const char* TRT_GUEST_ABI nt_wine_get_version(void) { return "9.0"; }

u32 TRT_GUEST_ABI nt_RtlVerifyVersionInfo(void* vi, u32 type_mask, u64 cond_mask) {
  if (!vi) return k_status_invalid_parameter;
  return trt_VerifyVersionInfoW(vi, type_mask, cond_mask) ? k_status_ok
                                                          : 0xC0000059u;  // STATUS_REVISION_MISMATCH
}

static bool nt_keyed_event_close(void* h);

u32 TRT_GUEST_ABI nt_NtClose(void* h) {
  if (!h || h == (void*)(uintptr_t)-1) return k_status_invalid_handle;
  if (nt_keyed_event_close(h)) return k_status_ok;
  return trt_CloseHandle(h) ? k_status_ok : k_status_invalid_handle;
}

static bool is_tiramisu_tagged_handle(void* h) {
  const uintptr_t hv = (uintptr_t)h;
  if (hv == (uintptr_t)-1 || hv == (uintptr_t)-2) return true;
  if ((hv >> 20) == 0x777u) return true;
  if ((hv & 0xFFF00000u) == 0x5B000000u) return true;
  if ((hv & 0xFF000000u) == 0x5C000000u) return true;  // pe32 threads
  if ((hv >> 28) == 2u || (hv >> 28) == 3u) return true;  // sync 0x25b/0x35b
  if ((hv & 0xFF000000u) == 0x77000000u) return true;
  if ((hv & 0xFF000000u) == 0x4D000000u) return true;
  if ((hv & 0xFF000000u) == 0x4B000000u) return true;  // keyed events
  return false;
}

u32 TRT_GUEST_ABI nt_NtQueryObject(void* h, u32 cls, void* buf, u32 len, u32* ret_len) {
  if (!h) return k_status_invalid_handle;
  if (!is_tiramisu_tagged_handle(h) && !trt_file_os(h)) {
    if (ret_len) *ret_len = 0u;
    return k_status_invalid_handle;
  }
  if (cls == 0 /* ObjectBasicInformation */) {
    if (ret_len) *ret_len = 56u;
    if (!buf || len < 56u) return 0xC0000004u;  // STATUS_INFO_LENGTH_MISMATCH
    memset(buf, 0, 56u);
    u32* d = (u32*)buf;
    d[2] = 1u;  // HandleCount
    d[3] = 1u;  // PointerCount
    return k_status_ok;
  }
  if (cls == 4 /* ObjectHandleFlagInformation */) {
    if (ret_len) *ret_len = 2u;
    if (!buf || len < 2u) return 0xC0000004u;
    memset(buf, 0, 2u);
    return k_status_ok;
  }
  if (ret_len) *ret_len = 0u;
  return 0xC0000002u;  // STATUS_NOT_IMPLEMENTED (safe: never hits OS handle check)
}

u32 TRT_GUEST_ABI nt_NtSetInformationObject(void* h, u32 cls, void* buf, u32 len) {
  (void)buf; (void)len; (void)cls;
  if (!h) return k_status_invalid_handle;
  if (!is_tiramisu_tagged_handle(h) && !trt_file_os(h)) return k_status_invalid_handle;
  return k_status_ok;
}


struct io_status_block {
  u64 status;
  u64 info;
};

// run111 (horizon-launcher os-fallback surface). The VFS is synchronous:
// no overlapped request is ever pending (cf. CancelIoEx ERROR_NOT_FOUND),
// there are no device ioctls (cf. DeviceIoControl INVALID_FUNCTION) and
// no IPC named pipes (cf. CreateNamedPipeW CALL_NOT_IMPLEMENTED).
u32 TRT_GUEST_ABI nt_NtCancelIoFileEx(void* h, void* request, void* iosb_ptr) {
  (void)request;
  io_status_block* iosb = (io_status_block*)iosb_ptr;
  extern int trt_file_is_regular_open(void* h);
  if (!trt_file_os(h) && !trt_file_is_regular_open(h)) {
    if (iosb) { iosb->status = k_status_invalid_handle; iosb->info = 0; }
    return k_status_invalid_handle;
  }
  if (iosb) { iosb->status = 0xC0000225u; iosb->info = 0; }  // STATUS_NOT_FOUND
  return 0xC0000225u;
}

u32 TRT_GUEST_ABI nt_NtDeviceIoControlFile(void* h, void* event, void* apc,
                                           void* ctx, void* iosb_ptr,
                                           u32 code, void* in_buf, u32 in_len,
                                           void* out_buf, u32 out_len) {
  (void)event; (void)apc; (void)ctx; (void)in_buf; (void)in_len;
  (void)out_buf; (void)out_len;
  io_status_block* iosb = (io_status_block*)iosb_ptr;
  extern int trt_file_is_regular_open(void* h);
  if (!trt_file_os(h) && !trt_file_is_regular_open(h)) {
    if (iosb) { iosb->status = k_status_invalid_handle; iosb->info = 0; }
    return k_status_invalid_handle;
  }
  char line[128];
  snprintf(line, sizeof(line),
           "ntdll: NtDeviceIoControlFile(0x%08x) -> "
           "STATUS_INVALID_DEVICE_REQUEST (no device ioctls)", code);
  trt_core_log(line);
  if (iosb) { iosb->status = 0xC0000010u; iosb->info = 0; }
  return 0xC0000010u;  // STATUS_INVALID_DEVICE_REQUEST
}

u32 TRT_GUEST_ABI nt_NtCreateNamedPipeFile(
    void** handle_out, u32 access, void* obj_attr, void* iosb_ptr,
    u32 share, u32 disposition, u32 options, u32 pipe_type, u32 read_mode,
    u32 completion_mode, u32 max_instances, u32 inbound_quota,
    u32 outbound_quota, void* timeout) {
  (void)access; (void)obj_attr; (void)share; (void)disposition; (void)options;
  (void)pipe_type; (void)read_mode; (void)completion_mode;
  (void)max_instances; (void)inbound_quota; (void)outbound_quota;
  (void)timeout;
  io_status_block* iosb = (io_status_block*)iosb_ptr;
  if (handle_out) *handle_out = nullptr;
  trt_core_log("ntdll: NtCreateNamedPipeFile -> STATUS_NOT_SUPPORTED "
               "(no IPC pipes)");
  if (iosb) { iosb->status = 0xC00000BBu; iosb->info = 0; }
  return 0xC00000BBu;  // STATUS_NOT_SUPPORTED
}

u32 TRT_GUEST_ABI nt_NtQueryInformationFile(void* h, void* iosb_ptr,
                                            void* info, u32 len, u32 cls) {
  extern int trt_file_is_regular_open(void* h);
  FILE* os = trt_file_os(h);
  const bool is_open = os || trt_file_is_regular_open(h);
  io_status_block* iosb = (io_status_block*)iosb_ptr;
  if (!is_open) {
    if (iosb) { iosb->status = k_status_invalid_handle; iosb->info = 0; }
    return k_status_invalid_handle;
  }
  if (!info) {
    if (iosb) { iosb->status = k_status_invalid_parameter; iosb->info = 0; }
    return k_status_invalid_parameter;
  }
  if (cls == 5 /* FileStandardInformation */) {
    if (len < 24) return k_status_invalid_parameter;
    u64 u_sz = 0;
    if (!trt_file_stat_size(h, &u_sz)) return k_status_invalid_handle;
    const i64 sz = (i64)u_sz;
    struct file_std_info {
      i64 alloc_size;
      i64 eof;
      u32 links;
      u8  delete_pending;
      u8  directory;
      u16 pad;
    };
    file_std_info* fsi = (file_std_info*)info;
    memset(fsi, 0, sizeof(*fsi));
    fsi->alloc_size = sz;
    fsi->eof = sz;
    fsi->links = 1;
    if (iosb) { iosb->status = k_status_ok; iosb->info = sizeof(*fsi); }
    return k_status_ok;
  }
  if (cls == 14 /* FilePositionInformation */) {
    if (len < 8) return k_status_invalid_parameter;
    if (!os) {
      if (iosb) { iosb->status = k_status_invalid_handle; iosb->info = 0; }
      return k_status_invalid_handle;
    }
    *(i64*)info = (i64)ftell(os);
    if (iosb) { iosb->status = k_status_ok; iosb->info = 8; }
    return k_status_ok;
  }
  if (cls == 9 /* FileNameInformation */) {
    if (len < 6) return k_status_invalid_parameter;
    const char* vp = trt_file_vpath(h);
    const char* rel = (vp && vp[0] && vp[1] == ':') ? vp + 2 : (vp ? vp : "\\");
    const u32 nchars = (u32)strlen(rel);
    const u32 bytes_needed = nchars * 2;
    *(u32*)info = bytes_needed;
    u16* dst = (u16*)((u8*)info + 4);
    const u32 max_chars = (len - 4) / 2;
    const u32 copy_chars = nchars < max_chars ? nchars : max_chars;
    for (u32 i = 0; i < copy_chars; ++i) dst[i] = (u16)(u8)rel[i];
    const u32 written = 4 + copy_chars * 2;
    const u32 st = (copy_chars < nchars) ? k_status_buffer_overflow : k_status_ok;
    if (iosb) { iosb->status = st; iosb->info = written; }
    return st;
  }
  if (cls == 4 /* FileBasicInformation */) {
    if (len < 40) return k_status_invalid_parameter;
    memset(info, 0, 40);
    const u64 now_ft = 133700000000000000ULL;
    u64* ts = (u64*)info;
    ts[0] = now_ft; ts[1] = now_ft; ts[2] = now_ft; ts[3] = now_ft;
    *(u32*)((u8*)info + 32) = 0x80u;  // FILE_ATTRIBUTE_NORMAL
    if (iosb) { iosb->status = k_status_ok; iosb->info = 40; }
    return k_status_ok;
  }
  if (cls == 6 /* FileInternalInformation */) {
    if (len < 8) return k_status_invalid_parameter;
    *(u64*)info = (u64)(uintptr_t)h;
    if (iosb) { iosb->status = k_status_ok; iosb->info = 8; }
    return k_status_ok;
  }
  if (cls == 7 /* FileEaInformation */ || cls == 8 /* FileAccessInformation */ ||
      cls == 16 /* FileModeInformation */ || cls == 17 /* FileAlignmentInformation */) {
    if (len < 4) return k_status_invalid_parameter;
    *(u32*)info = (cls == 8) ? 0x0012019Fu : 0u;
    if (iosb) { iosb->status = k_status_ok; iosb->info = 4; }
    return k_status_ok;
  }
  if (cls == 34 /* FileNetworkOpenInformation */) {
    if (len < 56) return k_status_invalid_parameter;
    u64 u_sz = 0;
    trt_file_stat_size(h, &u_sz);
    memset(info, 0, 56);
    const u64 now_ft = 133700000000000000ULL;
    u64* q = (u64*)info;
    q[0] = now_ft; q[1] = now_ft; q[2] = now_ft; q[3] = now_ft;
    q[4] = u_sz; q[5] = u_sz;
    *(u32*)((u8*)info + 48) = 0x80u;
    if (iosb) { iosb->status = k_status_ok; iosb->info = 56; }
    return k_status_ok;
  }
  if (cls == 18 /* FileAllInformation */) {
    if (len < 100) return k_status_invalid_parameter;
    memset(info, 0, len < 104 ? len : 104);
    u64 u_sz = 0;
    trt_file_stat_size(h, &u_sz);
    u8* p = (u8*)info;
    const u64 now_ft = 133700000000000000ULL;
    ((u64*)p)[0] = now_ft; ((u64*)p)[1] = now_ft; ((u64*)p)[2] = now_ft; ((u64*)p)[3] = now_ft;
    *(u32*)(p + 32) = 0x80u;
    *(i64*)(p + 40) = (i64)u_sz;
    *(i64*)(p + 48) = (i64)u_sz;
    *(u32*)(p + 56) = 1u;
    *(u64*)(p + 64) = (u64)(uintptr_t)h;
    *(u32*)(p + 76) = 0x0012019Fu;
    *(i64*)(p + 80) = os ? (i64)ftell(os) : 0;
    const char* vp = trt_file_vpath(h);
    const char* rel = (vp && vp[0] && vp[1] == ':') ? vp + 2 : (vp ? vp : "\\");
    const u32 nchars = (u32)strlen(rel);
    *(u32*)(p + 96) = nchars * 2u;
    u16* dst = (u16*)(p + 100);
    const u32 max_chars = (len - 100) / 2u;
    const u32 copy_chars = nchars < max_chars ? nchars : max_chars;
    for (u32 i = 0; i < copy_chars; ++i) dst[i] = (u16)(u8)rel[i];
    const u32 written = 100 + copy_chars * 2u;
    const u32 st = (copy_chars < nchars) ? k_status_buffer_overflow : k_status_ok;
    if (iosb) { iosb->status = st; iosb->info = written; }
    return st;
  }
  char line[144];
  snprintf(line, sizeof(line),
           "ntdll: NtQueryInformationFile(cls=%u) -> STATUS_NOT_IMPLEMENTED",
           cls);
  trt_core_log(line);
  if (iosb) { iosb->status = k_status_not_implemented; iosb->info = 0; }
  return k_status_not_implemented;
}

extern "C" void trt_telemetry_funnel_save(void) __attribute__((weak));
extern "C" int trt_file_is_save_path(void* h) __attribute__((weak));

u32 TRT_GUEST_ABI nt_NtWriteFile(void* h, void* ev, void* apc, void* apc_ctx,
                                 void* iosb_ptr, const void* buf, u32 len,
                                 const i64* byte_offset, void* key) {
  (void)ev; (void)apc; (void)apc_ctx; (void)key;
  io_status_block* iosb = (io_status_block*)iosb_ptr;
  const intptr_t hv = (intptr_t)h;
  if (hv == -10 || hv == -11 || hv == -12) {
    if (buf && len) {
      extern void console_log_bytes(const char* buf, u32 bytes);
      console_log_bytes((const char*)buf, len);
    }
    if (iosb) { iosb->status = k_status_ok; iosb->info = len; }
    return k_status_ok;
  }
  FILE* os = trt_file_os(h);
  if (!os) {
    if (iosb) { iosb->status = k_status_invalid_handle; iosb->info = 0; }
    return k_status_invalid_handle;
  }
  if (byte_offset && *byte_offset >= 0) {
    fseek(os, (long)*byte_offset, SEEK_SET);
  }
  const size_t wrote = (buf && len) ? fwrite(buf, 1, len, os) : 0;
  if (wrote > 0 && trt_telemetry_funnel_save && trt_file_is_save_path &&
      trt_file_is_save_path(h)) {
    trt_telemetry_funnel_save();
  }
  if (iosb) { iosb->status = k_status_ok; iosb->info = (u64)wrote; }
  return k_status_ok;
}


// ETW: console apps have no kernel ETW trace session; register returns a valid
// nonzero token and Write verbs succeed as no-ops; EventEnabled -> 0.
u32 TRT_GUEST_ABI nt_EtwEventRegister(const void* provider_id, void* callback,
                                      void* callback_ctx, u64* reg_handle) {
  (void)provider_id; (void)callback; (void)callback_ctx;
  if (reg_handle) *reg_handle = 0x45545701ull;
  return 0;
}
u32 TRT_GUEST_ABI nt_EtwEventUnregister(u64 reg_handle) {
  (void)reg_handle;
  return 0;
}
u32 TRT_GUEST_ABI nt_EtwEventWrite(u64 reg, const void* desc, u32 count,
                                   void* data) {
  (void)reg; (void)desc; (void)count; (void)data;
  return 0;
}
u32 TRT_GUEST_ABI nt_EtwEventWriteEx(u64 reg, const void* desc, u64 filter,
                                     u32 flags, const void* act,
                                     const void* rel_act, u32 count, void* data) {
  (void)reg; (void)desc; (void)filter; (void)flags;
  (void)act; (void)rel_act; (void)count; (void)data;
  return 0;
}
u32 TRT_GUEST_ABI nt_EtwEventWriteTransfer(u64 reg, const void* desc,
                                           const void* act, const void* rel,
                                           u32 count, void* data) {
  (void)reg; (void)desc; (void)act; (void)rel; (void)count; (void)data;
  return 0;
}
u32 TRT_GUEST_ABI nt_EtwEventWriteString(u64 reg, u8 level, u64 kw,
                                         const u16* str) {
  (void)reg; (void)level; (void)kw; (void)str;
  return 0;
}
u32 TRT_GUEST_ABI nt_EtwEventSetInformation(u64 reg, u32 cls, const void* info,
                                            u32 len) {
  (void)reg; (void)cls; (void)info; (void)len;
  return 0;
}
u8 TRT_GUEST_ABI nt_EtwEventEnabled(u64 reg, const void* desc) {
  (void)reg; (void)desc;
  return 0;  // tracing disabled
}
u32 TRT_GUEST_ABI nt_EtwEventActivityIdControl(u32 ctrl, void* guid) {
  if (!guid) return 87;  // ERROR_INVALID_PARAMETER
  if (ctrl == 1 /* GET */ || ctrl == 3 /* CREATE */ || ctrl == 4 /* GET_SET */) {
    memset(guid, 0, 16);
    ((u8*)guid)[0] = 0x54;  // 'T'
  }
  return 0;
}

u32 dos_to_ntstatus(u32 e) {
  switch (e) {
    case 0: return 0x00000000u;
    case 2: return k_status_object_name_not_found;
    case 3: return k_status_object_path_not_found;
    case 5: return 0xC0000022u;    // STATUS_ACCESS_DENIED
    case 6: return k_status_invalid_handle;
    case 8: return 0xC0000017u;    // STATUS_NO_MEMORY
    case 19: return k_status_write_protect;
    case 32: return k_status_sharing_violation;
    case 80: return k_status_name_collision;
    case 87: return 0xC000000Du;   // STATUS_INVALID_PARAMETER
    case 487: return 0xC0000018u;  // STATUS_CONFLICTING_ADDRESSES
    default: return 0xC0000001u;   // STATUS_UNSUCCESSFUL
  }
}

// .242 DIAG: bridged NtAllocateVirtualMemory(Ex) totals --
// nt_NtAllocateVirtualMemoryEx routes into trt_VirtualAlloc2
// -> trt_VirtualAlloc, so the .241 VALLOC-CUM 0 already
// covers this path; but VALLOC-CUM only logs per-caller at
// 256MB crossings and is snapshot-only. These two atomics
// are the committed, always-on witness: the VIDEO-SAMPLE
// line reads them every 5s, so a zero is PROVEN zero (a
// line every 5s), not absence of a line. If they ever go
// nonzero while VALLOC-CUM stays quiet, the two paths
// disagree and the ledger is wrong.
static std::atomic<unsigned long long> g_ntalloc242_calls{0};
static std::atomic<unsigned long long> g_ntalloc242_bytes{0};

u32 TRT_GUEST_ABI nt_NtAllocateVirtualMemoryEx(void* proc, void** base_ptr,
                                              u64* region_size, u32 alloc_type,
                                              u32 protect, void* ext_params,
                                              u32 param_count) {
  if (!base_ptr || !region_size || *region_size == 0) return 0xC000000Du;
  g_ntalloc242_calls.fetch_add(1, std::memory_order_relaxed);
  g_ntalloc242_bytes.fetch_add(*region_size, std::memory_order_relaxed);
  void* p = trt_VirtualAlloc2(proc, *base_ptr, *region_size, alloc_type,
                              protect, ext_params, param_count);
  if (!p) return dos_to_ntstatus(trt_GetLastError());
  *base_ptr = p;
  *region_size = (*region_size + 4095ULL) & ~4095ULL;
  return 0;
}

u32 TRT_GUEST_ABI nt_NtAllocateVirtualMemory(void* proc, void** base_ptr,
                                            u64 zero_bits, u64* region_size,
                                            u32 alloc_type, u32 protect) {
  (void)zero_bits;
  return nt_NtAllocateVirtualMemoryEx(proc, base_ptr, region_size, alloc_type,
                                      protect, nullptr, 0);
}

u32 TRT_GUEST_ABI nt_NtFreeVirtualMemory(void* proc, void** base_ptr,
                                        u64* region_size, u32 free_type) {
  (void)proc;
  if (!base_ptr || !region_size) return 0xC000000Du;
  if (!trt_VirtualFree(*base_ptr, *region_size, free_type)) {
    return dos_to_ntstatus(trt_GetLastError());
  }
  return 0;
}

u32 TRT_GUEST_ABI nt_NtProtectVirtualMemory(void* proc, void** base_ptr,
                                           u64* region_size, u32 new_prot,
                                           u32* old_prot) {
  (void)proc;
  if (!base_ptr || !region_size) return 0xC000000Du;
  u32 tmp_old = 0;
  if (!trt_VirtualProtect(*base_ptr, *region_size, new_prot,
                          old_prot ? old_prot : &tmp_old)) {
    return dos_to_ntstatus(trt_GetLastError());
  }
  return 0;
}

void TRT_GUEST_ABI nt_RtlGetDeviceFamilyInfoEnum(u64* uap_info,
                                                u32* dev_family,
                                                u32* dev_form) {
  if (uap_info) *uap_info = 0x000A00004A650000ULL;  // 10.0.19045.0
  if (dev_family) *dev_family = 3u;                 // DEVICEFAMILYINFOENUM_DESKTOP
  if (dev_form) *dev_form = 0u;                     // DEVICEFAMILYDEVICEFORM_UNKNOWN
}

struct nt_ansi_str {
  u16 length;
  u16 max_length;
  u32 pad;
  char* buffer;
};

u32 TRT_GUEST_ABI nt_LdrGetProcedureAddress(void* module, const nt_ansi_str* name,
                                             u32 ordinal, void** address) {
  gap_trace_record("LdrGetProcedureAddress");
  if (!address || (name && (name->length > name->max_length ||
          (!name->buffer && name->length)))) return k_status_invalid_parameter;
  if (!name && (ordinal == 0 || ordinal > 0xffff)) return k_status_invalid_parameter;

  std::string symbol;
  if (name && name->length) {
    if (memchr(name->buffer, '\0', name->length)) return k_status_invalid_parameter;
    try {
      symbol.assign(name->buffer, name->length);
    } catch (const std::bad_alloc&) {
      return 0xC0000017u;  // STATUS_NO_MEMORY
    }
  }
  const char* lookup = name ? symbol.c_str()
                            : reinterpret_cast<const char*>(static_cast<uintptr_t>(ordinal));
  const u32 previous_error = trt_GetLastError();
  void* resolved = trt_GetProcAddress(module, lookup);
  const u32 error = resolved ? 0 : trt_GetLastError();
  trt_SetLastError(previous_error);
  gap_trace_record("LdrGetProcedureAddress");
  const u32 status = resolved ? 0 : error == 6 ? 0xC0000135u : 0xC000007Au;
  if (resolved) *address = resolved;

  const char* mod = trt_images_name(module);
  if (!mod && trt_images_is_synthetic(module)) mod = trt_images_synth_name(module);
  char unknown_mod[64];
  if (!mod) {
    trt_images_format_unknown_handle(module, unknown_mod, sizeof(unknown_mod));
    mod = unknown_mod;
  }
  trt_ntdll_trace_ldr(mod, name ? symbol.c_str() : nullptr, ordinal, status);
  return status;
}

struct nt_unicode_str {
  u16 length;
  u16 max_length;
  u32 pad;
  u16* buffer;
};

// ---- NtCreateFile / NtReadFile: the native NT file surface, routed onto the
// same VFS the kernel32 CreateFileW bridge uses (trt_CreateFileW does the
// path resolution, image materialization, copy-on-write and handle alloc —
// NtCreateFile only translates the NT-shaped arguments onto it). ----

// OBJECT_ATTRIBUTES (x64): Length, RootDirectory, ObjectName, Attributes,
// SecurityDescriptor, SecurityQualityOfService.
struct nt_object_attr {
  u32 length;
  u32 pad;
  void* root_directory;
  nt_unicode_str* object_name;
  u32 attributes;
  u32 pad2;
  void* security_descriptor;
  void* security_qos;
};

// NT CreateDisposition -> kernel32 CreateFileW disposition.
// NT: 0 SUPERSEDE, 1 OPEN, 2 CREATE, 3 OPEN_IF, 4 OVERWRITE, 5 OVERWRITE_IF
// k32: 1 CREATE_NEW, 2 CREATE_ALWAYS, 3 OPEN_EXISTING, 4 OPEN_ALWAYS,
//      5 TRUNCATE_EXISTING
u32 nt_disp_to_k32(u32 disp) {
  switch (disp) {
    case 0: return 2;  // FILE_SUPERSEDE    -> CREATE_ALWAYS
    case 1: return 3;  // FILE_OPEN        -> OPEN_EXISTING
    case 2: return 1;  // FILE_CREATE      -> CREATE_NEW
    case 3: return 4;  // FILE_OPEN_IF     -> OPEN_ALWAYS
    case 4: return 5;  // FILE_OVERWRITE   -> TRUNCATE_EXISTING
    case 5: return 2;  // FILE_OVERWRITE_IF-> CREATE_ALWAYS
    default: return 0;
  }
}

// IOSB Information for a successful create/open (FILE_SUPERSEDED=0 .. )
u32 nt_disp_opened_info(u32 k32_disp) {
  switch (k32_disp) {
    case 1: return 2;  // FILE_CREATED
    case 2: return 3;  // FILE_OVERWRITTEN
    case 5: return 3;  // FILE_OVERWRITTEN
    default: return 1; // FILE_OPENED
  }
}

u32 TRT_GUEST_ABI nt_NtCreateFile(void** file_handle, u32 desired_access,
                                  void* obj_attr, void* iosb_ptr,
                                  const i64* allocation_size,
                                  u32 file_attributes, u32 share_access,
                                  u32 create_disposition, u32 create_options,
                                  void* ea_buffer, u32 ea_length) {
  (void)allocation_size; (void)file_attributes; (void)share_access;
  (void)ea_buffer; (void)ea_length;
  io_status_block* iosb = (io_status_block*)iosb_ptr;
  if (!file_handle || !obj_attr || !iosb) return k_status_invalid_parameter;
  *file_handle = nullptr;
  iosb->status = k_status_invalid_parameter;
  iosb->info = 0;
  nt_object_attr* oa = (nt_object_attr*)obj_attr;
  nt_unicode_str* us = oa->object_name;
  if (!us || !us->buffer || us->length < 2) {
    return k_status_invalid_parameter;
  }
  const auto fail = [&](u32 status) {
    iosb->status = status;
    return status;
  };
  if (us->length & 1u) return fail(k_status_object_name_invalid);
  const u16* name = us->buffer;
  u32 chars = us->length / 2u;
  if (chars >= 4 && name[0] == '\\' && name[1] == '?' && name[2] == '?' && name[3] == '\\') {
    name += 4;
    chars -= 4;
  }
  if (!chars) return fail(k_status_object_name_invalid);
  u16 wname[520];
  u32 prefix = 0;
  if (oa->root_directory && name[0] != '\\' && name[0] != '/' &&
      !(chars >= 2 && name[1] == ':')) {
    char base[512];
    if (!trt_file_copy_vpath(oa->root_directory, base, sizeof(base)))
      return fail(k_status_invalid_handle);
    const int converted = trt_MultiByteToWideChar(65001, 0, base, -1, wname, 519);
    if (converted <= 1) return fail(k_status_object_name_invalid);
    prefix = converted - 1;
    if (wname[prefix - 1] != '\\') wname[prefix++] = '\\';
  }
  if (prefix + chars >= sizeof(wname) / sizeof(wname[0]))
    return fail(k_status_object_name_invalid);
  for (u32 i = 0; i < chars; ++i) {
    if (!name[i]) return fail(k_status_object_name_invalid);
    wname[prefix + i] = name[i];
  }
  wname[prefix + chars] = 0;

  const u32 k32_disp = nt_disp_to_k32(create_disposition);
  if (!k32_disp) return fail(k_status_invalid_parameter);
  if ((create_options & 0x41u) == 0x41u) return fail(k_status_invalid_parameter);
  if (create_options & 0x41u) {
    const u32 attributes = trt_GetFileAttributesW(wname);
    if (create_options & 0x1u) {
      if (create_disposition != 1) return fail(k_status_not_implemented);
      if (attributes == UINT32_MAX) return fail(k_status_object_name_not_found);
      if (!(attributes & 0x10u)) return fail(0xC0000103u); // STATUS_NOT_A_DIRECTORY
      file_attributes |= 0x02000000u; // FILE_FLAG_BACKUP_SEMANTICS
    } else if (attributes != UINT32_MAX && (attributes & 0x10u)) {
      return fail(0xC00000BAu); // STATUS_FILE_IS_A_DIRECTORY
    }
  }
  // FILE_APPEND_DATA alone must still open for write.
  u32 access = desired_access;
  if (access & 0x4u) access |= 0x2u;
  void* h = trt_CreateFileW(wname, access, share_access, nullptr, k32_disp,
                            file_attributes, nullptr);
  if (!h || h == (void*)(uintptr_t)-1) {
    const u32 st = dos_to_ntstatus(trt_GetLastError());
    char line[160];
    snprintf(line, sizeof(line), "ntdll: NtCreateFile(disp=%u) -> 0x%08X",
             create_disposition, st);
    trt_core_log(line);
    iosb->status = st;
    return st;
  }
  *file_handle = h;
  iosb->status = k_status_ok;
  iosb->info = nt_disp_opened_info(k32_disp);
  return k_status_ok;
}


u32 TRT_GUEST_ABI nt_NtOpenFile(void** handle, u32 access, void* attributes,
                                void* iosb, u32 share, u32 options) {
  return nt_NtCreateFile(handle, access, attributes, iosb, nullptr, 0, share,
                         1, options, nullptr, 0);
}

u32 TRT_GUEST_ABI nt_NtReadFile(void* h, void* ev, void* apc, void* apc_ctx,
                                void* iosb_ptr, void* buf, u32 len,
                                const i64* byte_offset, void* key) {
  (void)ev; (void)apc; (void)apc_ctx; (void)key;
  io_status_block* iosb = (io_status_block*)iosb_ptr;
  const intptr_t hv = (intptr_t)h;
  if (hv == -10 || hv == -11 || hv == -12) {
    if (iosb) { iosb->status = k_status_end_of_file; iosb->info = 0; }
    return k_status_end_of_file;
  }
  FILE* os = trt_file_os(h);
  if (!os) {
    extern int trt_file_is_regular_open(void* h);
    if (!trt_file_is_regular_open(h)) {
      if (iosb) { iosb->status = k_status_invalid_handle; iosb->info = 0; }
      return k_status_invalid_handle;
    }
    if (!buf && len) {
      if (iosb) { iosb->status = k_status_invalid_parameter; iosb->info = 0; }
      return k_status_invalid_parameter;
    }
    if (len == 0) {
      if (iosb) { iosb->status = k_status_ok; iosb->info = 0; }
      return k_status_ok;
    }
    size_t got = 0;
    const u64 off = (byte_offset && *byte_offset >= 0) ? (u64)*byte_offset : 0;
    if (!trt_file_pread(h, off, buf, len, &got)) {
      if (iosb) { iosb->status = k_status_invalid_handle; iosb->info = 0; }
      return k_status_invalid_handle;
    }
    if (got == 0) {
      if (iosb) { iosb->status = k_status_end_of_file; iosb->info = 0; }
      return k_status_end_of_file;
    }
    if (iosb) { iosb->status = k_status_ok; iosb->info = (u64)got; }
    return k_status_ok;
  }
  if (!buf && len) {
    if (iosb) { iosb->status = k_status_invalid_parameter; iosb->info = 0; }
    return k_status_invalid_parameter;
  }
  if (byte_offset && *byte_offset >= 0) {
    fseek(os, (long)*byte_offset, SEEK_SET);
  }
  const size_t got = len ? fread(buf, 1, len, os) : 0;
  if (len == 0) {
    if (iosb) { iosb->status = k_status_ok; iosb->info = 0; }
    return k_status_ok;
  }
  if (got == 0) {
    // Read at end-of-file: STATUS_END_OF_FILE, zero bytes transferred.
    if (iosb) { iosb->status = k_status_end_of_file; iosb->info = 0; }
    return k_status_end_of_file;
  }
  if (iosb) { iosb->status = k_status_ok; iosb->info = (u64)got; }
  return k_status_ok;
}


// ---- Nt event surface: routed onto the SAME sync objects kernel32's
// CreateEventW/WaitForSingleObject bridge allocates (bridge_thread.cpp) —
// an event created through NtCreateEvent is signalable by kernel32 SetEvent
// and vice versa. ----

u32 TRT_GUEST_ABI nt_NtCreateEvent(void** event_handle, u32 desired_access,
                                   void* obj_attr, u32 event_type,
                                   u8 initial_state) {
  (void)desired_access;
  if (!event_handle) return k_status_invalid_parameter;
  *event_handle = nullptr;
  // EVENT_TYPE: 0 NotificationEvent (manual-reset), 1 SynchronizationEvent
  // (auto-reset). Anything else is not an event type.
  if (event_type > 1) return k_status_invalid_parameter;
  const u16* name = nullptr;
  u16 wname[256];
  const nt_object_attr* oa = (const nt_object_attr*)obj_attr;
  if (oa) {
    const nt_unicode_str* us = oa->object_name;
    if (us && us->buffer && us->length >= 2) {
      const u32 chars = us->length / 2u;
      const u32 cap = chars < 255u ? chars : 255u;
      for (u32 i = 0; i < cap; ++i) wname[i] = us->buffer[i];
      wname[cap] = 0;
      name = wname;
    }
  }
  const u64 h = trt_CreateEventW(nullptr, event_type == 0u, initial_state != 0,
                                 name);
  if (!h) return dos_to_ntstatus(trt_GetLastError());
  *event_handle = (void*)(uintptr_t)h;
  return k_status_ok;
}


u32 TRT_GUEST_ABI nt_NtSetEvent(void* h, i32* previous_state) {
  if (!h || h == (void*)(uintptr_t)-1) return k_status_invalid_handle;
  const u64 uh = (u64)(uintptr_t)h;
  // PreviousState: probe with a zero-timeout wait (non-consuming for a
  // manual-reset event; for an auto-reset event the consumed token is
  // restored by the SetEvent below, so the end state is identical).
  i32 prev = 0;
  if (trt_WaitForSingleObjectEx(uh, 0, 0) == 0) prev = 1;
  if (!trt_SetEvent(uh)) return k_status_invalid_handle;
  if (previous_state) *previous_state = prev;
  return k_status_ok;
}


u32 TRT_GUEST_ABI nt_NtWaitForSingleObject(void* h, u8 alertable,
                                           const i64* timeout) {
  if (!h || h == (void*)(uintptr_t)-1) return k_status_invalid_handle;
  u32 ms = 0xFFFFFFFFu;  // no timeout argument -> wait forever
  if (timeout) {
    const i64 v = *timeout;
    // 100-ns units, negative = relative to now. A positive value is an
    // absolute deadline; treated as relative here (games pass relative).
    u64 units = (v < 0) ? (u64)(-v) : (u64)v;
    ms = (u32)((units + 9999u) / 10000u);
  }
  const u32 r = trt_WaitForSingleObjectEx((u64)(uintptr_t)h, ms, alertable != 0);
  if (r == 0) return k_status_ok;
  if (r == 0x102u) return k_status_timeout;  // STATUS_TIMEOUT == WAIT_TIMEOUT
  return k_status_invalid_handle;
}

u32 TRT_GUEST_ABI nt_NtSignalAndWaitForSingleObject(void* signal_handle,
                                                    void* wait_handle,
                                                    u8 alertable,
                                                    const i64* timeout) {
  if (!signal_handle || signal_handle == (void*)(uintptr_t)-1) {
    return k_status_invalid_handle;
  }
  const u32 set_r = nt_NtSetEvent(signal_handle, nullptr);
  if (set_r != k_status_ok) return set_r;
  return nt_NtWaitForSingleObject(wait_handle, alertable, timeout);
}

// ---- RaiseFailFastException: the fast-fail path is HONORED. The guest
// asked to die; the same fatal path ExitProcess/TerminateProcess uses ends
// the process (the offline harness traps it via trt_boot_exit_trap). ----
u32 TRT_GUEST_ABI nt_RaiseFailFastException(void* exrec, void* ctx,
                                            u32 flags) {
  (void)exrec; (void)ctx; (void)flags;
  trt_core_log("ntdll: RaiseFailFastException -> fail-fast honored (exit)");
  // 0xC0000409 STATUS_STACK_BUFFER_OVERRUN / FAST_FAIL_FATAL_APP_EXIT;
  // trt_ExitProcess masks to the low byte for the host exit code.
  const u64 exit_caller =
      static_cast<u64>(reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
  trt_ExitProcess_with_caller_via(0x09, exit_caller, "RaiseFailFastException");
  return k_status_ok;  // unreachable when the exit path is honest
}

// ---- .212 DIAG: RtlExitUserProcess / NtTerminateProcess intercepts ----
// Neither was in the ntdll bridge table, so a guest calling them (import or
// GetProcAddress) got the REAL ntdll function and died with zero logging.
// Log + route onto the honest trt_ExitProcess / trt_TerminateProcess path.
// If the .211 silent death is one of these, the log line names it.
void TRT_GUEST_ABI nt_RtlExitUserProcess(u32 code) {
  const u64 exit_caller =
      static_cast<u64>(reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
  char line[128];
  snprintf(line, sizeof(line), "ntdll: RtlExitUserProcess(0x%08x) called", code);
  trt_core_log(line);
  trt_ExitProcess_with_caller_via(code, exit_caller, "RtlExitUserProcess");
}
u32 TRT_GUEST_ABI nt_NtTerminateProcess(void* proc, u32 code) {
  const u64 exit_caller =
      static_cast<u64>(reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
  char line[128];
  snprintf(line, sizeof(line), "ntdll: NtTerminateProcess(proc=%p code=0x%08x) called", proc, code);
  trt_core_log(line);
  // NT permits a null handle for termination of the calling process.
  if (!proc || proc == (void*)-1 || reinterpret_cast<uintptr_t>(proc) == 0xffffffffu) {
    trt_TerminateProcess_with_caller_via(reinterpret_cast<void*>(uintptr_t(-1)),
                                         code, exit_caller, "NtTerminateProcess");
    return 0;  // unreachable when the terminate path is honest
  }
  trt_core_log("ntdll: NtTerminateProcess foreign handle -> honest fail (no bridge kill)");
  return 0xC0000008u;  // STATUS_INVALID_HANDLE
}

std::mutex g_nt_str_mu;
std::unordered_set<void*> g_nt_str_allocs;

void nt_str_track(void* p) {
  if (!p) return;
  std::lock_guard<std::mutex> lk(g_nt_str_mu);
  g_nt_str_allocs.insert(p);
}

void nt_str_free_tracked(void* p) {
  if (!p) return;
  bool owned = false;
  {
    std::lock_guard<std::mutex> lk(g_nt_str_mu);
    auto it = g_nt_str_allocs.find(p);
    if (it != g_nt_str_allocs.end()) {
      g_nt_str_allocs.erase(it);
      owned = true;
    }
  }
  if (owned) free(p);
}

void TRT_GUEST_ABI nt_RtlInitAnsiString(nt_ansi_str* dst, const char* src) {
  if (!dst) return;
  if (!src) {
    dst->length = 0;
    dst->max_length = 0;
    dst->buffer = nullptr;
    return;
  }
  size_t len = strlen(src);
  if (len > 0xFFFEu) len = 0xFFFEu;
  dst->length = (u16)len;
  dst->max_length = (u16)(len + 1u);
  dst->buffer = (char*)src;
}

void TRT_GUEST_ABI nt_RtlInitUnicodeString(nt_unicode_str* dst, const u16* src) {
  if (!dst) return;
  if (!src) {
    dst->length = 0;
    dst->max_length = 0;
    dst->buffer = nullptr;
    return;
  }
  size_t n = 0;
  while (src[n] && n < 0x7FFEu) ++n;
  dst->length = (u16)(n * 2u);
  dst->max_length = (u16)((n + 1u) * 2u);
  dst->buffer = (u16*)src;
}

u32 TRT_GUEST_ABI nt_RtlAnsiStringToUnicodeString(nt_unicode_str* dst,
                                                 const nt_ansi_str* src,
                                                 u8 allocate) {
  if (!dst || !src) return 0xC000000Du;
  if (src->length == 0 || !src->buffer) {
    if (allocate) {
      u16* buf = (u16*)calloc(1, sizeof(u16));
      if (!buf) return 0xC0000017u;
      nt_str_track(buf);
      dst->buffer = buf;
      dst->length = 0;
      dst->max_length = 2;
    } else {
      dst->length = 0;
      if (dst->buffer && dst->max_length >= 2) dst->buffer[0] = 0;
    }
    return 0;
  }
  int wlen = trt_MultiByteToWideChar(0, 0, src->buffer, (i32)src->length, nullptr, 0);
  if (wlen < 0) wlen = 0;
  const u32 cap_bytes = (u32)(wlen * 2);
  if (cap_bytes > 0xFFFEu) return 0x80000005u;
  if (allocate) {
    u16* buf = (u16*)malloc(cap_bytes + 2u);
    if (!buf) return 0xC0000017u;
    int actual = wlen > 0 ? trt_MultiByteToWideChar(0, 0, src->buffer, (i32)src->length, buf, wlen) : 0;
    if (actual < 0) actual = 0;
    buf[actual] = 0;
    nt_str_track(buf);
    dst->buffer = buf;
    dst->length = (u16)(actual * 2);
    dst->max_length = (u16)(cap_bytes + 2u);
    return 0;
  }
  if (!dst->buffer || dst->max_length < cap_bytes + 2u) return 0x80000005u;
  int actual = wlen > 0 ? trt_MultiByteToWideChar(0, 0, src->buffer, (i32)src->length, dst->buffer, wlen) : 0;
  if (actual < 0) actual = 0;
  dst->buffer[actual] = 0;
  dst->length = (u16)(actual * 2);
  return 0;
}

u32 TRT_GUEST_ABI nt_RtlUnicodeStringToAnsiString(nt_ansi_str* dst,
                                                 const nt_unicode_str* src,
                                                 u8 allocate) {
  if (!dst || !src) return 0xC000000Du;
  const i32 wchars = (i32)(src->length / 2u);
  if (wchars == 0 || !src->buffer) {
    if (allocate) {
      char* buf = (char*)calloc(1, 1);
      if (!buf) return 0xC0000017u;
      nt_str_track(buf);
      dst->buffer = buf;
      dst->length = 0;
      dst->max_length = 1;
    } else {
      dst->length = 0;
      if (dst->buffer && dst->max_length >= 1) dst->buffer[0] = 0;
    }
    return 0;
  }
  int alen = trt_WideCharToMultiByte(0, 0, src->buffer, wchars, nullptr, 0, nullptr, nullptr);
  if (alen < 0) alen = 0;
  const u32 bytes = (u32)alen;
  if (bytes > 0xFFFEu) return 0x80000005u;
  if (allocate) {
    char* buf = (char*)malloc(bytes + 1u);
    if (!buf) return 0xC0000017u;
    if (alen > 0) {
      trt_WideCharToMultiByte(0, 0, src->buffer, wchars, buf, alen, nullptr, nullptr);
    }
    buf[alen] = 0;
    nt_str_track(buf);
    dst->buffer = buf;
    dst->length = (u16)bytes;
    dst->max_length = (u16)(bytes + 1u);
    return 0;
  }
  if (!dst->buffer || dst->max_length < bytes + 1u) return 0x80000005u;
  if (alen > 0) {
    trt_WideCharToMultiByte(0, 0, src->buffer, wchars, dst->buffer, alen, nullptr, nullptr);
  }
  dst->buffer[alen] = 0;
  dst->length = (u16)bytes;
  return 0;
}

void TRT_GUEST_ABI nt_RtlFreeUnicodeString(nt_unicode_str* s) {
  if (!s) return;
  nt_str_free_tracked(s->buffer);
  s->buffer = nullptr;
  s->length = 0;
  s->max_length = 0;
}

void TRT_GUEST_ABI nt_RtlFreeAnsiString(nt_ansi_str* s) {
  if (!s) return;
  nt_str_free_tracked(s->buffer);
  s->buffer = nullptr;
  s->length = 0;
  s->max_length = 0;
}

i32 TRT_GUEST_ABI nt_RtlCompareUnicodeString(const nt_unicode_str* s1,
                                            const nt_unicode_str* s2,
                                            u8 case_insensitive) {
  if (!s1 && !s2) return 0;
  if (!s1) return -1;
  if (!s2) return 1;
  const u32 n1 = s1->length / 2u;
  const u32 n2 = s2->length / 2u;
  const u32 n = n1 < n2 ? n1 : n2;
  for (u32 i = 0; i < n; ++i) {
    u16 c1 = s1->buffer ? s1->buffer[i] : 0;
    u16 c2 = s2->buffer ? s2->buffer[i] : 0;
    if (case_insensitive) {
      if (c1 >= 'a' && c1 <= 'z') c1 -= 32;
      if (c2 >= 'a' && c2 <= 'z') c2 -= 32;
    }
    if (c1 != c2) return (c1 < c2) ? -1 : 1;
  }
  if (n1 == n2) return 0;
  return (n1 < n2) ? -1 : 1;
}

u8 TRT_GUEST_ABI nt_RtlEqualUnicodeString(const nt_unicode_str* s1,
                                         const nt_unicode_str* s2,
                                         u8 case_insensitive) {
  if (!s1 || !s2) return (s1 == s2) ? 1 : 0;
  if (s1->length != s2->length) return 0;
  return nt_RtlCompareUnicodeString(s1, s2, case_insensitive) == 0 ? 1 : 0;
}

u32 TRT_GUEST_ABI nt_RtlGetLastWin32Error(void) { return trt_GetLastError(); }
void TRT_GUEST_ABI nt_RtlSetLastWin32Error(u32 e) { trt_SetLastError(e); }

// run388: the current-user key path for the player account
// (S-1-5-88-1-1001, the same SID the token bridge reports). The buffer
// is tracked so RtlFreeUnicodeString releases it like any other
// Rtl-allocated string. Nt*Key in bridge_reg maps this path to HKCU.
u32 TRT_GUEST_ABI nt_RtlFormatCurrentUserKeyPath(nt_unicode_str* out) {
  if (!out) return 0xC000000Du;  // STATUS_INVALID_PARAMETER
  static const char k_path[] = "\\Registry\\User\\S-1-5-88-1-1001";
  const u32 chars = (u32)(sizeof(k_path) - 1);
  u16* buf = (u16*)malloc((chars + 1u) * sizeof(u16));
  if (!buf) return 0xC0000017u;  // STATUS_NO_MEMORY
  for (u32 i = 0; i < chars; ++i) buf[i] = (u16)(u8)k_path[i];
  buf[chars] = 0;
  nt_str_track(buf);
  out->buffer = buf;
  out->length = (u16)(chars * 2u);
  out->max_length = (u16)((chars + 1u) * 2u);
  return 0;
}

// No NTSTATUS is retained per-thread by this bridge (the Win32 last
// error is); STATUS_SUCCESS is the honest answer, not a stale code.
u32 TRT_GUEST_ABI nt_RtlGetLastNtStatus(void) { return 0; }

// ---- System / Process / VirtualMemory Query Surfaces -----------------------
static u32 nt_cpu_count() {
  u32 n = (u32)std::thread::hardware_concurrency();
  return n ? n : 8u;
}

#pragma pack(push, 1)
struct nt_system_basic_info {
  u32 reserved;
  u32 timer_resolution;
  u32 page_size;
  u32 number_of_physical_pages;
  u32 lowest_physical_page_number;
  u32 highest_physical_page_number;
  u32 allocation_granularity;
  u32 abi_pad; // real x64 ABI: 4 bytes pad before the ULONG_PTR fields (sizeof must be 64)
  u64 minimum_user_mode_address;
  u64 maximum_user_mode_address;
  u64 active_processors_affinity_mask;
  u8 number_of_processors;
  u8 pad[7];
};
struct nt_system_processor_info {
  u16 processor_architecture;
  u16 processor_level;
  u16 processor_revision;
  u16 maximum_processors;
  u32 processor_feature_bits;
};
struct nt_system_logical_proc_info {
  u64 processor_mask;
  u32 relationship;
  u32 pad;
  u64 flags[2];
};
struct nt_process_basic_info {
  u64 exit_status;
  u64 peb_base_address;
  u64 affinity_mask;
  u64 base_priority;
  u64 unique_process_id;
  u64 inherited_from_unique_process_id;
};
#pragma pack(pop)

u32 TRT_GUEST_ABI nt_NtQuerySystemInformation(u32 cls, void* buf, u32 len,
                                             u32* ret_len) {
  const u32 cpus = nt_cpu_count();
  if (cls == 0 /*SystemBasicInformation*/) {
    if (ret_len) *ret_len = (u32)sizeof(nt_system_basic_info);
    if (!buf || len < sizeof(nt_system_basic_info)) return 0xC0000004u; // STATUS_INFO_LENGTH_MISMATCH
    nt_system_basic_info sbi{};
    sbi.timer_resolution = 156250;
    sbi.page_size = 4096u;
    sbi.number_of_physical_pages = 5u * 1024u * 256u; // 5 GiB in 4K pages
    sbi.lowest_physical_page_number = 1u;
    sbi.highest_physical_page_number = sbi.number_of_physical_pages;
    sbi.allocation_granularity = 65536u;
    sbi.minimum_user_mode_address = 0x0000000000010000ULL;
    sbi.maximum_user_mode_address = 0x00007FFFFFFEFFFFULL;
    sbi.active_processors_affinity_mask = (cpus >= 64) ? ~0ULL : ((1ULL << cpus) - 1ULL);
    sbi.number_of_processors = (u8)(cpus > 255 ? 255 : cpus);
    memcpy(buf, &sbi, sizeof(sbi));
    return 0u;
  }
  if (cls == 1 /*SystemProcessorInformation*/) {
    if (ret_len) *ret_len = (u32)sizeof(nt_system_processor_info);
    if (!buf || len < sizeof(nt_system_processor_info)) return 0xC0000004u;
    nt_system_processor_info spi{};
    spi.processor_architecture = 9; // PROCESSOR_ARCHITECTURE_AMD64
    spi.processor_level = 23;       // AMD Zen 2 family
    spi.processor_revision = 0x4700;
    spi.maximum_processors = (u16)(cpus > 65535 ? 65535 : cpus);
    spi.processor_feature_bits = 0x3FFFFFFFu;
    memcpy(buf, &spi, sizeof(spi));
    return 0u;
  }
  if (cls == 2 /*SystemPerformanceInformation*/) {
    const u32 min_sz = 48u;
    if (ret_len) *ret_len = len ? len : min_sz;
    if (!buf || len < min_sz) return 0xC0000004u;
    memset(buf, 0, len);
    return 0u;
  }
  if (cls == 3 /*SystemTimeOfDayInformation*/) {
    const u32 need = 48u;
    if (ret_len) *ret_len = need;
    if (!buf || len < need) return 0xC0000004u;
    memset(buf, 0, need);
    const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const u64 cur_ft = 116444736000000000ULL + (u64)(now_ns > 0 ? now_ns / 100 : 0);
    u64* q = (u64*)buf;
    q[0] = cur_ft - 600000000ULL;
    q[1] = cur_ft;
    q[2] = 0ULL;
    return 0u;
  }
  if (cls == 8 /*SystemProcessorPerformanceInformation*/) {
    const u32 entry_sz = 48u;
    const u32 need = entry_sz * cpus;
    if (ret_len) *ret_len = need;
    if (!buf || len < entry_sz) return 0xC0000004u;
    const u32 count = (len / entry_sz) < cpus ? (len / entry_sz) : cpus;
    memset(buf, 0, count * entry_sz);
    if (ret_len) *ret_len = count * entry_sz;
    return 0u;
  }
  if (cls == 55 /*SystemNumaHighestNodeNumber*/) {
    if (ret_len) *ret_len = 4u;
    if (!buf || len < 4u) return 0xC0000004u;
    *(u32*)buf = 0u;
    return 0u;
  }
  if (cls == 107 /*SystemLogicalProcessorInformationEx*/) {
    const u32 need = 48u;
    if (ret_len) *ret_len = need;
    if (!buf || len < need) return 0xC0000004u;
    memset(buf, 0, need);
    u32* u = (u32*)buf;
    u[0] = 0u;
    u[1] = need;
    *(u16*)((u8*)buf + 30) = 1u;
    *(u64*)((u8*)buf + 32) = (cpus >= 64) ? ~0ULL : ((1ULL << cpus) - 1ULL);
    return 0u;
  }
  if (cls == 73 /*SystemLogicalProcessorInformation*/) {
    const u32 need = (u32)sizeof(nt_system_logical_proc_info);
    if (ret_len) *ret_len = need;
    if (!buf || len < need) return 0xC0000004u;
    nt_system_logical_proc_info lpi{};
    lpi.processor_mask = (cpus >= 64) ? ~0ULL : ((1ULL << cpus) - 1ULL);
    lpi.relationship = 0; // RelationProcessorCore
    memcpy(buf, &lpi, sizeof(lpi));
    return 0u;
  }
  if (cls == 5 /*SystemProcessInformation*/) {
    // Minimal single-process entry: NextEntryOffset=0, NumberOfThreads=1, ImageName empty.
    const u32 need = 256u;
    if (ret_len) *ret_len = need;
    if (!buf || len < need) return 0xC0000004u;
    memset(buf, 0, need);
    u32* u32s = (u32*)buf;
    u32s[1] = 1u; // NumberOfThreads
    return 0u;
  }
  char line[128];
  snprintf(line, sizeof(line),
           "ntdll: NtQuerySystemInformation(class=%u) -> STATUS_NOT_IMPLEMENTED", cls);
  trt_core_log(line);
  return 0xC0000002u; // STATUS_NOT_IMPLEMENTED
}

u32 TRT_GUEST_ABI nt_NtSetInformationThread(void* thread, u32 cls, void* info,
                                            u32 len) {
  (void)thread;
  (void)cls;
  (void)info;
  (void)len;
  // Advisory thread settings (ThreadHideFromDebugger=17, ThreadName=38,
  // priority/affinity classes): the bridge owns the real threads, so accept
  // and succeed. This must never fall through to the system ntdll: the raw
  // call hard-fails under the console sandbox and takes the host down with
  // STATUS_INVALID_HANDLE (Bloons TD Battles, PE32 Unity, 0xc0000008).
  return 0u;
}

u32 TRT_GUEST_ABI nt_NtQueryInformationProcess(void* proc, u32 cls, void* buf,
                                                u32 len, u32* ret_len) {
  (void)proc;
  if (cls == 0 /*ProcessBasicInformation*/) {
    if (ret_len) *ret_len = (u32)sizeof(nt_process_basic_info);
    if (!buf || len < sizeof(nt_process_basic_info)) return 0xC0000004u;
    nt_process_basic_info pbi{};
    pbi.exit_status = 259u; // STILL_ACTIVE
    pbi.affinity_mask = (nt_cpu_count() >= 64) ? ~0ULL : ((1ULL << nt_cpu_count()) - 1ULL);
    pbi.base_priority = 8;
    pbi.unique_process_id = 1000u;
    pbi.inherited_from_unique_process_id = 100u;
    memcpy(buf, &pbi, sizeof(pbi));
    return 0u;
  }
  if (cls == 7 /*ProcessDebugPort*/ || cls == 26 /*ProcessWow64Information*/) {
    if (ret_len) *ret_len = 8u;
    if (!buf || len < 8u) return 0xC0000004u;
    *(u64*)buf = 0ULL;
    return 0u;
  }
  if (cls == 30 /*ProcessDebugObjectHandle*/) {
    if (ret_len) *ret_len = 8u;
    if (!buf || len < 8u) return 0xC0000004u;
    *(u64*)buf = 0ULL;
    return 0xC0000353u; // STATUS_PORT_NOT_SET
  }
  if (cls == 31 /*ProcessDebugFlags*/) {
    if (ret_len) *ret_len = 4u;
    if (!buf || len < 4u) return 0xC0000004u;
    *(u32*)buf = 1u; // PROCESS_DEBUG_INHERIT (not debugged)
    return 0u;
  }
  if (cls == 27 /*ProcessImageFileName*/ || cls == 43 /*ProcessImageFileNameWin32*/) {
    const char* path = (cls == 43) ? "Z:\\game.exe" : "\\Device\\HarddiskVolume1\\game.exe";
    const u32 chars = (u32)strlen(path);
    const u32 str_bytes = chars * 2u;
    const u32 need = (u32)sizeof(nt_unicode_str) + str_bytes + 2u;
    if (ret_len) *ret_len = need;
    if (!buf || len < need) return 0xC0000004u;
    auto* us = (nt_unicode_str*)buf;
    u16* wstr = (u16*)((u8*)buf + sizeof(nt_unicode_str));
    for (u32 i = 0; i < chars; ++i) wstr[i] = (u16)(u8)path[i];
    wstr[chars] = 0;
    us->length = (u16)str_bytes;
    us->max_length = (u16)(str_bytes + 2u);
    us->buffer = wstr;
    return 0u;
  }
  if (cls == 4 /*ProcessTimes*/) {
    if (ret_len) *ret_len = 32u;
    if (!buf || len < 32u) return 0xC0000004u;
    const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const u64 cur_ft = 116444736000000000ULL + (u64)(now_ns > 0 ? now_ns / 100 : 0);
    u64* q = (u64*)buf;
    q[0] = cur_ft - 10000000ULL;
    q[1] = 0ULL;
    q[2] = 10000ULL;
    q[3] = 10000ULL;
    return 0u;
  }
  if (cls == 20 /*ProcessHandleCount*/) {
    if (ret_len) *ret_len = 4u;
    if (!buf || len < 4u) return 0xC0000004u;
    *(u32*)buf = 32u;
    return 0u;
  }
  if (cls == 24 /*ProcessSessionInformation*/) {
    if (ret_len) *ret_len = 4u;
    if (!buf || len < 4u) return 0xC0000004u;
    *(u32*)buf = 1u;
    return 0u;
  }
  if (cls == 36 /*ProcessCookie*/) {
    if (ret_len) *ret_len = 4u;
    if (!buf || len < 4u) return 0xC0000004u;
    *(u32*)buf = 0x54525431u;
    return 0u;
  }
  char line[128];
  snprintf(line, sizeof(line),
           "ntdll: NtQueryInformationProcess(class=%u) -> STATUS_NOT_IMPLEMENTED", cls);
  trt_core_log(line);
  return 0xC0000002u;
}

u32 TRT_GUEST_ABI nt_NtQueryVirtualMemory(void* proc, const void* addr, u32 cls,
                                          void* buf, u64 len, u64* ret_len) {
  (void)proc;
  if (cls == 0 /*MemoryBasicInformation*/) {
    const u64 wrote = trt_VirtualQuery(addr, buf, len);
    if (ret_len) *ret_len = wrote;
    return wrote ? 0u : 0xC000000Du;
  }
  char line[128];
  snprintf(line, sizeof(line),
           "ntdll: NtQueryVirtualMemory(class=%u) -> STATUS_NOT_IMPLEMENTED", cls);
  trt_core_log(line);
  return 0xC0000002u;
}

// --- Bun / WebKit startup primitives ---------------------------------------
// opcode-level runtimes (Bun, V8) park on futexes through the Rtl* names and
// seed their PRNG through ProcessPrng.  Without these the loader synthesises
// a return-0 thunk and the runtime corrupts itself during startup.
extern "C" int TRT_STDCALL trt_WaitOnAddress(volatile void*, void*, u32, u32);
extern "C" void TRT_STDCALL trt_WakeByAddressSingle(volatile void*);
extern "C" void TRT_STDCALL trt_WakeByAddressAll(volatile void*);
extern "C" int TRT_STDCALL trt_InitializeSynchronizationBarrier(void*, i32, i32);
extern "C" int TRT_STDCALL trt_EnterSynchronizationBarrier(void*, u32);
extern "C" int TRT_STDCALL trt_DeleteSynchronizationBarrier(void*);
extern "C" int TRT_STDCALL trt_InitializeSListHead(void*);
extern "C" void* TRT_STDCALL trt_FirstEntrySList(const void*);
extern "C" void* TRT_STDCALL trt_InterlockedPushEntrySList(void*, void*);
extern "C" void* TRT_STDCALL trt_InterlockedPopEntrySList(void*);
extern "C" void* TRT_STDCALL trt_InterlockedFlushSList(void*);
extern "C" u16 TRT_STDCALL trt_QueryDepthSList(void*);
extern "C" void* TRT_STDCALL trt_InterlockedPushListSList(void*, void*, void*, u32);
extern "C" void* TRT_STDCALL trt_InterlockedPushListSListEx(void*, void*, void*, u32);

static u64 nt_now_filetime() {
  const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  return 116444736000000000ULL + (u64)(now_ns > 0 ? now_ns / 100 : 0);
}

static u32 nt_timeout_to_ms(const i64* timeout) {
  if (!timeout) return 0xFFFFFFFFu;
  const i64 v = *timeout;
  if (v == 0) return 0u;
  if (v < 0) {
    const u64 units = (u64)(-v);
    const u64 ms = (units + 9999ULL) / 10000ULL;
    return ms >= 0xFFFFFFFFULL ? 0xFFFFFFFEu : (u32)ms;
  }
  const u64 now_ft = nt_now_filetime();
  if ((u64)v <= now_ft) return 0u;
  const u64 delta = (u64)v - now_ft;
  const u64 ms = (delta + 9999ULL) / 10000ULL;
  return ms >= 0xFFFFFFFFULL ? 0xFFFFFFFEu : (u32)ms;
}

static u32 TRT_STDCALL nt_RtlWaitOnAddress(volatile void* addr, void* cmp,
                                           u64 size,
                                           const long long* timeout) {
  if (!addr || !cmp || (size != 1 && size != 2 && size != 4 && size != 8)) {
    return k_status_invalid_parameter;
  }
  const u32 ms = nt_timeout_to_ms((const i64*)timeout);
  const int ok = trt_WaitOnAddress(addr, cmp, (u32)size, ms);
  if (ok) return k_status_ok;
  return (trt_GetLastError() == 1460u) ? k_status_timeout : k_status_invalid_parameter;
}

static void TRT_STDCALL nt_RtlWakeAddressSingle(void* addr) {
  trt_WakeByAddressSingle((volatile void*)addr);
}

static void TRT_STDCALL nt_RtlWakeAddressAll(void* addr) {
  trt_WakeByAddressAll((volatile void*)addr);
}

// Growable function tables are a JIT unwinding detail; recording nothing is
// safe (unwinds fall back to the frame pointer), returning failure is not.
static u32 TRT_STDCALL nt_RtlAddGrowableFunctionTable(void** table,
                                                      void* fn_table,
                                                      u32 entry_count,
                                                      u32 max_count,
                                                      u64 range_base,
                                                      u64 range_end) {
  (void)fn_table; (void)entry_count; (void)max_count;
  (void)range_base; (void)range_end;
  if (table) *table = nullptr;
  return 0;
}

static void TRT_STDCALL nt_RtlDeleteGrowableFunctionTable(void* table) {
  (void)table;
}

static void TRT_STDCALL nt_RtlGrowFunctionTable(void* table, u32 new_count) {
  (void)table; (void)new_count;
}

static u16 TRT_STDCALL nt_RtlCaptureStackBackTrace(u32 frames, u32 skip,
                                                   void** out, u32* hash) {
#if defined(_WIN32)
  return (u16)::CaptureStackBackTrace(skip, frames, out, (DWORD*)hash);
#else
  (void)frames; (void)skip; (void)out;
  if (hash) *hash = 0;
  return 0;
#endif
}

static u32 TRT_GUEST_ABI nt_NtQueryDirectoryFile(
    void* file_handle, void* event, void* apc_routine, void* apc_ctx,
    void* io_status, void* file_info, u32 length, u32 info_class,
    u8 return_single, const void* file_name, u8 restart_scan) {
  (void)apc_ctx;
  auto* iosb = (io_status_block*)io_status;
  if (!iosb) return k_status_invalid_parameter;
  iosb->info = 0;
  if (!file_handle || !file_info || !length) {
    iosb->status = k_status_invalid_parameter;
    return k_status_invalid_parameter;
  }
  if (apc_routine) {
    iosb->status = k_status_not_implemented;
    return k_status_not_implemented;
  }
  const auto* mask = (const nt_unicode_str*)file_name;
  if (mask && ((mask->length & 1u) || mask->length > 510u ||
               (mask->length && !mask->buffer))) {
    iosb->status = k_status_invalid_parameter;
    return k_status_invalid_parameter;
  }
  u32 bytes = 0;
  const u32 status = trt_file_query_directory(
      file_handle, file_info, length, info_class, return_single != 0,
      mask ? mask->buffer : nullptr, mask ? mask->length / 2u : 0,
      restart_scan != 0, &bytes);
  iosb->status = status;
  iosb->info = bytes;
  if (event) trt_SetEvent((u64)(uintptr_t)event);
  return status;
}

static u32 TRT_GUEST_ABI nt_NtQueryDirectoryFileEx(
    void* file_handle, void* event, void* apc_routine, void* apc_ctx,
    void* io_status, void* file_info, u32 length, u32 info_class,
    u32 query_flags, const void* file_name) {
  if (query_flags & ~3u) {
    if (auto* iosb = (io_status_block*)io_status)
      *iosb = {k_status_not_implemented, 0};
    return k_status_not_implemented;
  }
  return nt_NtQueryDirectoryFile(file_handle, event, apc_routine, apc_ctx,
                                io_status, file_info, length, info_class,
                                (query_flags & 2u) != 0, file_name,
                                (query_flags & 1u) != 0);
}

// ============================================================================
// Wine POSIX-to-MSIX ntdll completion batch (sync, keyed events, SRW/CondVar/
// CS/RunOnce, timing/QPC, sections, thread/file info, RTL strings/paths/GUID/
// CRC32/PRNG/heap/version)
// ============================================================================

static const u16* nt_extract_oa_name(const void* obj_attr, u16* buf, u32 cap) {
  if (!obj_attr || !buf || cap < 2) return nullptr;
  const auto* oa = (const nt_object_attr*)obj_attr;
  const nt_unicode_str* us = oa->object_name;
  if (!us || !us->buffer || us->length < 2) return nullptr;
  u32 chars = us->length / 2u;
  if (chars >= cap) chars = cap - 1u;
  for (u32 i = 0; i < chars; ++i) buf[i] = us->buffer[i];
  buf[chars] = 0;
  return buf;
}

static u32 TRT_GUEST_ABI nt_NtOpenEvent(void** event_handle, u32 desired_access,
                                        void* obj_attr) {
  if (!event_handle) return k_status_invalid_parameter;
  *event_handle = nullptr;
  u16 wname[256];
  const u16* name = nt_extract_oa_name(obj_attr, wname, 256);
  if (!name) return k_status_object_name_invalid;
  const u64 h = trt_OpenEventW(desired_access, 0, name);
  if (!h) return k_status_object_name_not_found;
  *event_handle = (void*)(uintptr_t)h;
  return k_status_ok;
}

static u32 TRT_GUEST_ABI nt_NtResetEvent(void* h, i32* previous_state) {
  if (!h || h == (void*)(uintptr_t)-1) return k_status_invalid_handle;
  const u64 uh = (u64)(uintptr_t)h;
  i32 prev = 0;
  if (trt_WaitForSingleObjectEx(uh, 0, 0) == 0) prev = 1;
  if (!trt_ResetEvent(uh)) return k_status_invalid_handle;
  if (previous_state) *previous_state = prev;
  return k_status_ok;
}

static u32 TRT_GUEST_ABI nt_NtClearEvent(void* h) {
  if (!h || h == (void*)(uintptr_t)-1) return k_status_invalid_handle;
  return trt_ResetEvent((u64)(uintptr_t)h) ? k_status_ok : k_status_invalid_handle;
}

static u32 TRT_GUEST_ABI nt_NtPulseEvent(void* h, i32* previous_state) {
  if (!h || h == (void*)(uintptr_t)-1) return k_status_invalid_handle;
  const u64 uh = (u64)(uintptr_t)h;
  i32 prev = 0;
  if (trt_WaitForSingleObjectEx(uh, 0, 0) == 0) prev = 1;
  if (!trt_PulseEvent(uh)) return k_status_invalid_handle;
  if (previous_state) *previous_state = prev;
  return k_status_ok;
}

static u32 TRT_GUEST_ABI nt_NtQueryEvent(void* h, u32 cls, void* info, u32 len,
                                         u32* ret_len) {
  if (!h || h == (void*)(uintptr_t)-1) return k_status_invalid_handle;
  if (cls != 0 /*EventBasicInformation*/) return k_status_invalid_parameter;
  if (ret_len) *ret_len = 8u;
  if (!info || len < 8u) return 0xC0000004u;
  const u32 r = trt_WaitForSingleObjectEx((u64)(uintptr_t)h, 0, 0);
  if (r != 0u && r != 0x102u) return k_status_invalid_handle;
  u32* out = (u32*)info;
  out[0] = 0u;
  out[1] = (r == 0u) ? 1u : 0u;
  return k_status_ok;
}

static u32 TRT_GUEST_ABI nt_NtCreateMutant(void** mutant_handle, u32 desired_access,
                                           void* obj_attr, u8 initial_owner) {
  (void)desired_access;
  if (!mutant_handle) return k_status_invalid_parameter;
  *mutant_handle = nullptr;
  u16 wname[256];
  const u16* name = nt_extract_oa_name(obj_attr, wname, 256);
  const u64 h = trt_CreateMutexW(nullptr, initial_owner != 0, name);
  if (!h) return dos_to_ntstatus(trt_GetLastError());
  *mutant_handle = (void*)(uintptr_t)h;
  return k_status_ok;
}

static u32 TRT_GUEST_ABI nt_NtOpenMutant(void** mutant_handle, u32 desired_access,
                                         void* obj_attr) {
  if (!mutant_handle) return k_status_invalid_parameter;
  *mutant_handle = nullptr;
  u16 wname[256];
  const u16* name = nt_extract_oa_name(obj_attr, wname, 256);
  if (!name) return k_status_object_name_invalid;
  const u64 h = trt_OpenMutexW(desired_access, 0, name);
  if (!h) return k_status_object_name_not_found;
  *mutant_handle = (void*)(uintptr_t)h;
  return k_status_ok;
}

static u32 TRT_GUEST_ABI nt_NtReleaseMutant(void* h, i32* previous_count) {
  if (!h || h == (void*)(uintptr_t)-1) return k_status_invalid_handle;
  if (!trt_ReleaseMutex((u64)(uintptr_t)h)) {
    const u32 err = trt_GetLastError();
    return (err == 288u) ? 0xC0000046u : k_status_invalid_handle;
  }
  if (previous_count) *previous_count = 0;
  return k_status_ok;
}

static u32 TRT_GUEST_ABI nt_NtCreateSemaphore(void** sem_handle, u32 desired_access,
                                              void* obj_attr, i32 initial_count,
                                              i32 maximum_count) {
  (void)desired_access;
  if (!sem_handle) return k_status_invalid_parameter;
  *sem_handle = nullptr;
  if (maximum_count <= 0 || initial_count < 0 || initial_count > maximum_count) {
    return k_status_invalid_parameter;
  }
  u16 wname[256];
  const u16* name = nt_extract_oa_name(obj_attr, wname, 256);
  const u64 h = trt_CreateSemaphoreW(nullptr, (u32)initial_count,
                                     (u32)maximum_count, name);
  if (!h) return dos_to_ntstatus(trt_GetLastError());
  *sem_handle = (void*)(uintptr_t)h;
  return k_status_ok;
}

static u32 TRT_GUEST_ABI nt_NtOpenSemaphore(void** sem_handle, u32 desired_access,
                                            void* obj_attr) {
  if (!sem_handle) return k_status_invalid_parameter;
  *sem_handle = nullptr;
  u16 wname[256];
  const u16* name = nt_extract_oa_name(obj_attr, wname, 256);
  if (!name) return k_status_object_name_invalid;
  const u64 h = trt_OpenSemaphoreW(desired_access, 0, name);
  if (!h) return k_status_object_name_not_found;
  *sem_handle = (void*)(uintptr_t)h;
  return k_status_ok;
}

static u32 TRT_GUEST_ABI nt_NtReleaseSemaphore(void* h, i32 release_count,
                                               i32* previous_count) {
  if (!h || h == (void*)(uintptr_t)-1) return k_status_invalid_handle;
  if (release_count <= 0) return k_status_invalid_parameter;
  u32 prev = 0;
  if (!trt_ReleaseSemaphore((u64)(uintptr_t)h, (u32)release_count, &prev)) {
    const u32 err = trt_GetLastError();
    return (err == 298u) ? 0xC0000047u : k_status_invalid_handle;
  }
  if (previous_count) *previous_count = (i32)prev;
  return k_status_ok;
}

static u32 TRT_GUEST_ABI nt_NtWaitForMultipleObjects(u32 count,
                                                     void* const* handles,
                                                     u32 wait_type,
                                                     u8 alertable,
                                                     const i64* timeout) {
  if (!count || count > 64u || !handles || wait_type > 1u) {
    return k_status_invalid_parameter;
  }
  u64 h64[64];
  for (u32 i = 0; i < count; ++i) {
    if (!handles[i] || handles[i] == (void*)(uintptr_t)-1) {
      return k_status_invalid_handle;
    }
    h64[i] = (u64)(uintptr_t)handles[i];
  }
  const u32 ms = nt_timeout_to_ms(timeout);
  const int wait_all = (wait_type == 0u) ? 1 : 0;
  const u32 r = trt_WaitForMultipleObjectsEx(count, h64, wait_all, ms, alertable != 0);
  if (r == 0xFFFFFFFFu) return k_status_invalid_handle;
  if (r == 0x102u) return k_status_timeout;
  return r;
}

// ---- Keyed Events ----

struct keyed_waiter {
  bool done = false;
  std::condition_variable cv;
};

struct keyed_event_obj {
  std::mutex mu;
  std::unordered_map<uintptr_t, std::deque<keyed_waiter*>> waiters;
  std::unordered_map<uintptr_t, std::deque<keyed_waiter*>> releasers;
  std::string name;
};

static std::mutex g_ke_table_mu;
static u32 g_ke_next_id = 1;
static std::unordered_map<u64, std::shared_ptr<keyed_event_obj>> g_ke_handles;
static std::unordered_map<std::string, std::weak_ptr<keyed_event_obj>> g_ke_named;
static std::shared_ptr<keyed_event_obj> g_ke_default;

static std::shared_ptr<keyed_event_obj> ke_lookup(void* h) {
  std::lock_guard<std::mutex> lk(g_ke_table_mu);
  if (!h) {
    if (!g_ke_default) g_ke_default = std::make_shared<keyed_event_obj>();
    return g_ke_default;
  }
  auto it = g_ke_handles.find((u64)(uintptr_t)h);
  return (it != g_ke_handles.end()) ? it->second : nullptr;
}

static bool nt_keyed_event_close(void* h) {
  const uintptr_t hv = (uintptr_t)h;
  if ((hv & 0xFF000000u) != 0x4B000000u) return false;
  std::lock_guard<std::mutex> lk(g_ke_table_mu);
  return g_ke_handles.erase((u64)hv) > 0;
}

static std::string u16_to_ascii_lower(const u16* s) {
  std::string out;
  if (!s) return out;
  while (*s) {
    u16 c = *s++;
    if (c >= 'A' && c <= 'Z') c += 32;
    out.push_back((char)(c & 0x7Fu));
  }
  return out;
}

static u32 TRT_GUEST_ABI nt_NtCreateKeyedEvent(void** handle_out, u32 access,
                                               void* obj_attr, u32 flags) {
  (void)access; (void)flags;
  if (!handle_out) return k_status_invalid_parameter;
  *handle_out = nullptr;
  u16 wname[256];
  const u16* name = nt_extract_oa_name(obj_attr, wname, 256);
  std::string key = u16_to_ascii_lower(name);

  std::lock_guard<std::mutex> lk(g_ke_table_mu);
  std::shared_ptr<keyed_event_obj> obj;
  if (!key.empty()) {
    auto it = g_ke_named.find(key);
    if (it != g_ke_named.end()) obj = it->second.lock();
  }
  if (!obj) {
    obj = std::make_shared<keyed_event_obj>();
    obj->name = key;
    if (!key.empty()) g_ke_named[key] = obj;
  }
  const u64 h = 0x4B000000ULL | (u64)(g_ke_next_id++ & 0x00FFFFFFu);
  g_ke_handles[h] = std::move(obj);
  *handle_out = (void*)(uintptr_t)h;
  return k_status_ok;
}

static u32 TRT_GUEST_ABI nt_NtOpenKeyedEvent(void** handle_out, u32 access,
                                             void* obj_attr) {
  (void)access;
  if (!handle_out) return k_status_invalid_parameter;
  *handle_out = nullptr;
  u16 wname[256];
  const u16* name = nt_extract_oa_name(obj_attr, wname, 256);
  if (!name) return k_status_object_name_invalid;
  std::string key = u16_to_ascii_lower(name);

  std::lock_guard<std::mutex> lk(g_ke_table_mu);
  auto it = g_ke_named.find(key);
  if (it == g_ke_named.end()) return k_status_object_name_not_found;
  auto obj = it->second.lock();
  if (!obj) return k_status_object_name_not_found;
  const u64 h = 0x4B000000ULL | (u64)(g_ke_next_id++ & 0x00FFFFFFu);
  g_ke_handles[h] = std::move(obj);
  *handle_out = (void*)(uintptr_t)h;
  return k_status_ok;
}

static u32 ke_rendezvous(const std::shared_ptr<keyed_event_obj>& obj,
                         uintptr_t key, bool is_release, const i64* timeout) {
  if (key & 1u) return 0xC00000EFu;
  const u32 ms = nt_timeout_to_ms(timeout);
  std::unique_lock<std::mutex> lk(obj->mu);
  auto& peer_q = is_release ? obj->waiters[key] : obj->releasers[key];
  if (!peer_q.empty()) {
    keyed_waiter* peer = peer_q.front();
    peer_q.pop_front();
    peer->done = true;
    peer->cv.notify_one();
    return k_status_ok;
  }
  if (ms == 0u) return k_status_timeout;
  keyed_waiter self;
  auto& my_q = is_release ? obj->releasers[key] : obj->waiters[key];
  my_q.push_back(&self);
  if (ms == 0xFFFFFFFFu) {
    self.cv.wait(lk, [&] { return self.done; });
  } else {
    self.cv.wait_for(lk, std::chrono::milliseconds(ms), [&] { return self.done; });
  }
  if (self.done) return k_status_ok;
  for (auto it = my_q.begin(); it != my_q.end(); ++it) {
    if (*it == &self) { my_q.erase(it); break; }
  }
  return k_status_timeout;
}

static u32 TRT_GUEST_ABI nt_NtWaitForKeyedEvent(void* h, const void* key,
                                                u8 alertable, const i64* timeout) {
  (void)alertable;
  auto obj = ke_lookup(h);
  if (!obj) return k_status_invalid_handle;
  return ke_rendezvous(obj, (uintptr_t)key, false, timeout);
}

static u32 TRT_GUEST_ABI nt_NtReleaseKeyedEvent(void* h, const void* key,
                                                u8 alertable, const i64* timeout) {
  (void)alertable;
  auto obj = ke_lookup(h);
  if (!obj) return k_status_invalid_handle;
  return ke_rendezvous(obj, (uintptr_t)key, true, timeout);
}

// ---- RTL SRWLock, ConditionVariable, CriticalSection, RunOnce ----

static void TRT_GUEST_ABI nt_RtlInitializeSRWLock(void* srw) {
  trt_InitializeSRWLock(srw);
}
static void TRT_GUEST_ABI nt_RtlAcquireSRWLockExclusive(void* srw) {
  trt_AcquireSRWLockExclusive(srw);
}
static void TRT_GUEST_ABI nt_RtlAcquireSRWLockShared(void* srw) {
  trt_AcquireSRWLockShared(srw);
}
static void TRT_GUEST_ABI nt_RtlReleaseSRWLockExclusive(void* srw) {
  trt_ReleaseSRWLockExclusive(srw);
}
static void TRT_GUEST_ABI nt_RtlReleaseSRWLockShared(void* srw) {
  trt_ReleaseSRWLockShared(srw);
}
static u8 TRT_GUEST_ABI nt_RtlTryAcquireSRWLockExclusive(void* srw) {
  return trt_TryAcquireSRWLockExclusive(srw) ? 1u : 0u;
}
static u8 TRT_GUEST_ABI nt_RtlTryAcquireSRWLockShared(void* srw) {
  return trt_TryAcquireSRWLockShared(srw) ? 1u : 0u;
}

static void TRT_GUEST_ABI nt_RtlInitializeConditionVariable(void* cv) {
  trt_InitializeConditionVariable(cv);
}
static u32 TRT_GUEST_ABI nt_RtlSleepConditionVariableSRW(void* cv, void* srw,
                                                         const i64* timeout,
                                                         u32 flags) {
  if (!cv || !srw) return k_status_invalid_parameter;
  const u32 ms = nt_timeout_to_ms(timeout);
  if (trt_SleepConditionVariableSRW(cv, srw, ms, flags)) return k_status_ok;
  return (trt_GetLastError() == 1460u) ? k_status_timeout : k_status_invalid_parameter;
}
static u32 TRT_GUEST_ABI nt_RtlSleepConditionVariableCS(void* cv, void* cs,
                                                        const i64* timeout) {
  if (!cv || !cs) return k_status_invalid_parameter;
  const u32 ms = nt_timeout_to_ms(timeout);
  if (trt_SleepConditionVariableCS(cv, cs, ms)) return k_status_ok;
  return (trt_GetLastError() == 1460u) ? k_status_timeout : k_status_invalid_parameter;
}
static void TRT_GUEST_ABI nt_RtlWakeConditionVariable(void* cv) {
  trt_WakeConditionVariable(cv);
}
static void TRT_GUEST_ABI nt_RtlWakeAllConditionVariable(void* cv) {
  trt_WakeAllConditionVariable(cv);
}

// RTL_BARRIER (same 32-byte block the kernel32 barrier uses).
static u32 TRT_GUEST_ABI nt_RtlInitBarrier(void* barrier, i32 total, i32 spin) {
  if (!barrier) return k_status_invalid_parameter;
  return trt_InitializeSynchronizationBarrier(barrier, total, spin)
             ? k_status_ok
             : k_status_invalid_parameter;
}
static u8 TRT_GUEST_ABI nt_RtlBarrier(void* barrier, u32 flags) {
  if (!barrier) return 0u;
  return trt_EnterSynchronizationBarrier(barrier, flags) ? 1u : 0u;
}
static void TRT_GUEST_ABI nt_RtlDeleteBarrier(void* barrier) {
  trt_DeleteSynchronizationBarrier(barrier);
}

// Native SList names (kernel32 forwards to these on desktop Windows).
static void TRT_GUEST_ABI nt_RtlInitializeSListHead(void* head) {
  trt_InitializeSListHead(head);
}
static void* TRT_GUEST_ABI nt_RtlFirstEntrySList(const void* head) {
  return trt_FirstEntrySList(head);
}
static void* TRT_GUEST_ABI nt_RtlInterlockedPushEntrySList(void* head, void* entry) {
  return trt_InterlockedPushEntrySList(head, entry);
}
static void* TRT_GUEST_ABI nt_RtlInterlockedPopEntrySList(void* head) {
  return trt_InterlockedPopEntrySList(head);
}
static void* TRT_GUEST_ABI nt_RtlInterlockedFlushSList(void* head) {
  return trt_InterlockedFlushSList(head);
}
static u16 TRT_GUEST_ABI nt_RtlQueryDepthSList(void* head) {
  return trt_QueryDepthSList(head);
}
static void* TRT_GUEST_ABI nt_RtlInterlockedPushListSList(void* head, void* entry,
                                                          void* last, u32 count) {
  return trt_InterlockedPushListSList(head, entry, last, count);
}
static void* TRT_GUEST_ABI nt_RtlInterlockedPushListSListEx(void* head, void* entry,
                                                            void* last, u32 count) {
  return trt_InterlockedPushListSListEx(head, entry, last, count);
}

static u32 TRT_GUEST_ABI nt_RtlInitializeCriticalSection(void* cs) {
  if (!cs) return k_status_invalid_parameter;
  return trt_InitializeCriticalSection(cs) ? k_status_ok : 0xC0000017u;
}
static u32 TRT_GUEST_ABI nt_RtlInitializeCriticalSectionAndSpinCount(void* cs, u32 spin) {
  if (!cs) return k_status_invalid_parameter;
  return trt_InitializeCriticalSectionAndSpinCount2(cs, spin) ? k_status_ok : 0xC0000017u;
}
static u32 TRT_GUEST_ABI nt_RtlInitializeCriticalSectionEx(void* cs, u32 spin, u32 flags) {
  (void)flags;
  if (!cs) return k_status_invalid_parameter;
  return trt_InitializeCriticalSectionAndSpinCount2(cs, spin) ? k_status_ok : 0xC0000017u;
}
static u32 TRT_GUEST_ABI nt_RtlEnterCriticalSection(void* cs) {
  if (!cs) return k_status_invalid_parameter;
  trt_EnterCriticalSection(cs);
  return k_status_ok;
}
static u8 TRT_GUEST_ABI nt_RtlTryEnterCriticalSection(void* cs) {
  if (!cs) return 0u;
  return trt_TryEnterCriticalSection(cs) ? 1u : 0u;
}
static u32 TRT_GUEST_ABI nt_RtlLeaveCriticalSection(void* cs) {
  if (!cs) return k_status_invalid_parameter;
  trt_LeaveCriticalSection(cs);
  return k_status_ok;
}
static u32 TRT_GUEST_ABI nt_RtlDeleteCriticalSection(void* cs) {
  if (!cs) return k_status_invalid_parameter;
  trt_DeleteCriticalSection(cs);
  return k_status_ok;
}

static void TRT_GUEST_ABI nt_RtlRunOnceInitialize(void* run_once) {
  if (!run_once) return;
  auto* cell = reinterpret_cast<std::atomic<uintptr_t>*>(run_once);
  cell->store(0, std::memory_order_release);
}

static u32 TRT_GUEST_ABI nt_RtlRunOnceBeginInitialize(void* run_once, u32 flags,
                                                      void** context) {
  if (!run_once) return k_status_invalid_parameter;
  if ((flags & 1u) && (flags & 2u)) return k_status_invalid_parameter;
  auto* cell = reinterpret_cast<std::atomic<uintptr_t>*>(run_once);
  for (;;) {
    uintptr_t val = cell->load(std::memory_order_acquire);
    const uintptr_t state = val & 3u;
    if (state == 2u) {
      if (context) *context = (void*)(val & ~(uintptr_t)3u);
      return k_status_ok;
    }
    if (flags & 1u) {
      return 0xC0000001u;
    }
    if (state == 0u) {
      const uintptr_t target = (flags & 2u) ? 3u : 1u;
      if (cell->compare_exchange_strong(val, target, std::memory_order_acq_rel)) {
        return 0x00000103u;
      }
      continue;
    }
    if (state == 3u) {
      if (flags & 2u) return 0x00000103u;
      return k_status_invalid_parameter;
    }
    uintptr_t cmp = val;
    trt_WaitOnAddress(run_once, &cmp, (u32)sizeof(uintptr_t), 0xFFFFFFFFu);
  }
}

static u32 TRT_GUEST_ABI nt_RtlRunOnceComplete(void* run_once, u32 flags, void* context) {
  if (!run_once) return k_status_invalid_parameter;
  if (((uintptr_t)context & 3u) != 0u) return k_status_invalid_parameter;
  auto* cell = reinterpret_cast<std::atomic<uintptr_t>*>(run_once);
  if (flags & 4u) {
    cell->store(0u, std::memory_order_release);
    trt_WakeByAddressAll(run_once);
    return k_status_ok;
  }
  const uintptr_t done = ((uintptr_t)context) | 2u;
  if (flags & 2u) {
    uintptr_t cur = cell->load(std::memory_order_acquire);
    while ((cur & 3u) != 2u) {
      if (cell->compare_exchange_strong(cur, done, std::memory_order_acq_rel)) {
        trt_WakeByAddressAll(run_once);
        return k_status_ok;
      }
    }
    return 0xC0000001u;
  }
  cell->store(done, std::memory_order_release);
  trt_WakeByAddressAll(run_once);
  return k_status_ok;
}

typedef u32 (TRT_GUEST_ABI *nt_run_once_init_fn)(void* run_once, void* param, void** ctx);

static u32 TRT_GUEST_ABI nt_RtlRunOnceExecuteOnce(void* run_once, void* init_fn,
                                                  void* param, void** context) {
  if (!run_once || !init_fn) return k_status_invalid_parameter;
  void* local_ctx = nullptr;
  u32 st = nt_RtlRunOnceBeginInitialize(run_once, 0u, &local_ctx);
  if (st == k_status_ok) {
    if (context) *context = local_ctx;
    return k_status_ok;
  }
  if (st != 0x00000103u) return st;
  auto fn = (nt_run_once_init_fn)init_fn;
  const u32 ok = fn(run_once, param, &local_ctx);
  if (ok) {
    st = nt_RtlRunOnceComplete(run_once, 0u, local_ctx);
    if (st == k_status_ok && context) *context = local_ctx;
    return st;
  }
  nt_RtlRunOnceComplete(run_once, 4u, nullptr);
  return 0xC0000001u;
}

// ---- Timing / Delay / Yield / Performance Counter ----

static u32 TRT_GUEST_ABI nt_NtDelayExecution(u8 alertable, const i64* interval) {
  if (!interval) return k_status_invalid_parameter;
  const u32 ms = nt_timeout_to_ms(interval);
  const u32 r = trt_SleepEx(ms, alertable != 0);
  return (r == 0xC0u) ? 0x000000C0u : k_status_ok;
}

static u32 TRT_GUEST_ABI nt_NtYieldExecution(void) {
  return trt_SwitchToThread() ? k_status_ok : 0x40000024u;
}

static u32 TRT_GUEST_ABI nt_NtQueryPerformanceCounter(i64* counter, i64* frequency) {
  if (!counter) return k_status_invalid_parameter;
  trt_QueryPerformanceCounter(counter);
  if (frequency) trt_QueryPerformanceFrequency(frequency);
  return k_status_ok;
}

static u8 TRT_GUEST_ABI nt_RtlQueryPerformanceCounter(i64* counter) {
  if (!counter) return 0u;
  return trt_QueryPerformanceCounter(counter) ? 1u : 0u;
}

static u8 TRT_GUEST_ABI nt_RtlQueryPerformanceFrequency(i64* frequency) {
  if (!frequency) return 0u;
  return trt_QueryPerformanceFrequency(frequency) ? 1u : 0u;
}

static u32 TRT_GUEST_ABI nt_NtQuerySystemTime(i64* sys_time) {
  if (!sys_time) return k_status_invalid_parameter;
  *sys_time = (i64)nt_now_filetime();
  return k_status_ok;
}

static i64 TRT_GUEST_ABI nt_RtlGetSystemTimePrecise(void) {
  return (i64)nt_now_filetime();
}

// ---- Sections / Memory Mapping ----

static u32 TRT_GUEST_ABI nt_NtCreateSection(void** section_handle, u32 desired_access,
                                            void* obj_attr, const i64* max_size,
                                            u32 page_prot, u32 alloc_attrs,
                                            void* file_handle) {
  (void)desired_access; (void)alloc_attrs;
  if (!section_handle) return k_status_invalid_parameter;
  *section_handle = nullptr;
  const u64 sz = (max_size && *max_size > 0) ? (u64)(*max_size) : 0ULL;
  u16 wname[256];
  const u16* name = nt_extract_oa_name(obj_attr, wname, 256);
  const u64 hf = file_handle ? (u64)(uintptr_t)file_handle : ~0ULL;
  const u64 h = trt_CreateFileMappingW(hf, nullptr, page_prot ? page_prot : 0x04u,
                                       (u32)(sz >> 32), (u32)sz, name);
  if (!h) return dos_to_ntstatus(trt_GetLastError());
  *section_handle = (void*)(uintptr_t)h;
  return k_status_ok;
}

static u32 TRT_GUEST_ABI nt_NtOpenSection(void** section_handle, u32 desired_access,
                                          void* obj_attr) {
  if (!section_handle) return k_status_invalid_parameter;
  *section_handle = nullptr;
  u16 wname[256];
  const u16* name = nt_extract_oa_name(obj_attr, wname, 256);
  if (!name) return k_status_object_name_invalid;
  const u64 h = trt_OpenFileMappingW(desired_access, 0, name);
  if (!h) return k_status_object_name_not_found;
  *section_handle = (void*)(uintptr_t)h;
  return k_status_ok;
}

static u32 TRT_GUEST_ABI nt_NtMapViewOfSection(void* section_handle,
                                               void* process_handle,
                                               void** base_address,
                                               u64 zero_bits, u64 commit_size,
                                               i64* section_offset,
                                               u64* view_size,
                                               u32 inherit_disposition,
                                               u32 alloc_type,
                                               u32 win32_protect) {
  (void)process_handle; (void)zero_bits; (void)commit_size;
  (void)inherit_disposition; (void)alloc_type;
  if (!section_handle || !base_address || !view_size) return k_status_invalid_parameter;
  const u64 off = section_offset ? (u64)(*section_offset) : 0ULL;
  u32 access = 0x0004u;
  const u32 p = win32_protect & 0xFFu;
  if (p == 0x04u || p == 0x08u || p == 0x40u || p == 0x80u) access |= 0x0002u;
  if (p == 0x10u || p == 0x20u || p == 0x40u || p == 0x80u) access |= 0x0020u;
  void* view = trt_MapViewOfFileEx((u64)(uintptr_t)section_handle, access,
                                   (u32)(off >> 32), (u32)off,
                                   *view_size, *base_address);
  if (!view) return dos_to_ntstatus(trt_GetLastError());
  *base_address = view;
  if (*view_size == 0) *view_size = 0x1000ULL;
  return k_status_ok;
}

static u32 TRT_GUEST_ABI nt_NtUnmapViewOfSection(void* process_handle,
                                                 void* base_address) {
  (void)process_handle;
  if (!base_address) return k_status_invalid_parameter;
  return trt_UnmapViewOfFile(base_address) ? k_status_ok : 0xC0000019u;
}

static u32 TRT_GUEST_ABI nt_NtFlushVirtualMemory(void* process_handle,
                                                 void** base_address,
                                                 u64* region_size,
                                                 void* io_status) {
  (void)process_handle;
  auto* iosb = (io_status_block*)io_status;
  if (!base_address || !*base_address) {
    if (iosb) { iosb->status = k_status_invalid_parameter; iosb->info = 0; }
    return k_status_invalid_parameter;
  }
  const u64 sz = region_size ? *region_size : 0ULL;
  trt_FlushViewOfFile(*base_address, sz);
  if (iosb) { iosb->status = k_status_ok; iosb->info = sz; }
  return k_status_ok;
}

// ---- Thread / File Info & Flush ----

static u32 TRT_GUEST_ABI nt_NtQueryInformationThread(void* thread, u32 cls,
                                                     void* buf, u32 len,
                                                     u32* ret_len) {
  (void)thread;
  if (cls == 0 /*ThreadBasicInformation*/) {
    const u32 need = 48u;
    if (ret_len) *ret_len = need;
    if (!buf || len < need) return 0xC0000004u;
    memset(buf, 0, need);
    u32* u = (u32*)buf;
    u[0] = 259u;
    ((u64*)buf)[2] = (u64)trt_GetCurrentProcessId();
    ((u64*)buf)[3] = (u64)trt_GetCurrentThreadId();
    ((u64*)buf)[4] = 0xFFULL;
    return k_status_ok;
  }
  if (cls == 1 /*ThreadTimes*/) {
    if (ret_len) *ret_len = 32u;
    if (!buf || len < 32u) return 0xC0000004u;
    const u64 cur_ft = nt_now_filetime();
    u64* q = (u64*)buf;
    q[0] = cur_ft - 1000000ULL;
    q[1] = 0ULL;
    q[2] = 1000ULL;
    q[3] = 1000ULL;
    return k_status_ok;
  }
  if (cls == 9 /*ThreadQuerySetWin32StartAddress*/) {
    if (ret_len) *ret_len = 8u;
    if (!buf || len < 8u) return 0xC0000004u;
    *(u64*)buf = 0ULL;
    return k_status_ok;
  }
  if (cls == 16 /*ThreadIsIoPending*/) {
    if (ret_len) *ret_len = 4u;
    if (!buf || len < 4u) return 0xC0000004u;
    *(u32*)buf = 0u;
    return k_status_ok;
  }
  if (cls == 17 /*ThreadHideFromDebugger*/) {
    if (ret_len) *ret_len = 1u;
    if (!buf || len < 1u) return 0xC0000004u;
    *(u8*)buf = 0u;
    return k_status_ok;
  }
  return k_status_not_implemented;
}

static u32 TRT_GUEST_ABI nt_NtSetInformationFile(void* h, void* iosb_ptr,
                                                 void* info, u32 len, u32 cls) {
  auto* iosb = (io_status_block*)iosb_ptr;
  FILE* os = trt_file_os(h);
  if (!os) {
    if (iosb) { iosb->status = k_status_invalid_handle; iosb->info = 0; }
    return k_status_invalid_handle;
  }
  if (!info) {
    if (iosb) { iosb->status = k_status_invalid_parameter; iosb->info = 0; }
    return k_status_invalid_parameter;
  }
  if (cls == 14 /*FilePositionInformation*/) {
    if (len < 8u) return k_status_invalid_parameter;
    const i64 pos = *(const i64*)info;
    if (pos < 0 || fseek(os, (long)pos, SEEK_SET) != 0) {
      if (iosb) { iosb->status = k_status_invalid_parameter; iosb->info = 0; }
      return k_status_invalid_parameter;
    }
    if (iosb) { iosb->status = k_status_ok; iosb->info = 0; }
    return k_status_ok;
  }
  if (cls == 20 /*FileEndOfFileInformation*/) {
    if (len < 8u) return k_status_invalid_parameter;
    const i64 eof = *(const i64*)info;
    if (eof < 0) return k_status_invalid_parameter;
    fflush(os);
#if !defined(_WIN32)
    if (ftruncate(fileno(os), (off_t)eof) != 0) {
      if (iosb) { iosb->status = k_status_invalid_parameter; iosb->info = 0; }
      return k_status_invalid_parameter;
    }
#endif
    if (iosb) { iosb->status = k_status_ok; iosb->info = 0; }
    return k_status_ok;
  }
  if (cls == 4 /*FileBasicInformation*/ || cls == 13 /*FileDispositionInformation*/) {
    if (iosb) { iosb->status = k_status_ok; iosb->info = 0; }
    return k_status_ok;
  }
  if (iosb) { iosb->status = k_status_not_implemented; iosb->info = 0; }
  return k_status_not_implemented;
}

static u32 TRT_GUEST_ABI nt_NtFlushBuffersFile(void* h, void* iosb_ptr) {
  auto* iosb = (io_status_block*)iosb_ptr;
  FILE* os = trt_file_os(h);
  if (!os) {
    if (iosb) { iosb->status = k_status_invalid_handle; iosb->info = 0; }
    return k_status_invalid_handle;
  }
  fflush(os);
  if (iosb) { iosb->status = k_status_ok; iosb->info = 0; }
  return k_status_ok;
}

// ---- RTL Unicode String & Path Utilities ----

static u32 TRT_GUEST_ABI nt_RtlInitUnicodeStringEx(nt_unicode_str* dst, const u16* src) {
  if (!dst) return k_status_invalid_parameter;
  if (!src) {
    dst->length = 0;
    dst->max_length = 0;
    dst->buffer = nullptr;
    return k_status_ok;
  }
  size_t n = 0;
  while (src[n]) {
    ++n;
    if (n > 0x7FFEu) return 0xC0000106u;
  }
  dst->length = (u16)(n * 2u);
  dst->max_length = (u16)((n + 1u) * 2u);
  dst->buffer = (u16*)src;
  return k_status_ok;
}

static u32 TRT_GUEST_ABI nt_RtlAppendUnicodeToString(nt_unicode_str* dst, const u16* src) {
  if (!dst) return k_status_invalid_parameter;
  if (!src) return k_status_ok;
  size_t n = 0;
  while (src[n] && n < 0x8000u) ++n;
  const u32 add_bytes = (u32)(n * 2u);
  if ((u32)dst->length + add_bytes > (u32)dst->max_length) {
    return 0xC0000023u;
  }
  if (add_bytes && !dst->buffer) return k_status_invalid_parameter;
  if (add_bytes) {
    memcpy((u8*)dst->buffer + dst->length, src, add_bytes);
    dst->length = (u16)(dst->length + add_bytes);
  }
  if ((u32)dst->length + 2u <= (u32)dst->max_length && dst->buffer) {
    dst->buffer[dst->length / 2u] = 0;
  }
  return k_status_ok;
}

static u32 TRT_GUEST_ABI nt_RtlAppendUnicodeStringToString(nt_unicode_str* dst,
                                                           const nt_unicode_str* src) {
  if (!dst) return k_status_invalid_parameter;
  if (!src || src->length == 0) return k_status_ok;
  if (!src->buffer || !dst->buffer) return k_status_invalid_parameter;
  if ((u32)dst->length + (u32)src->length > (u32)dst->max_length) {
    return 0xC0000023u;
  }
  memcpy((u8*)dst->buffer + dst->length, src->buffer, src->length);
  dst->length = (u16)(dst->length + src->length);
  if ((u32)dst->length + 2u <= (u32)dst->max_length) {
    dst->buffer[dst->length / 2u] = 0;
  }
  return k_status_ok;
}

static void TRT_GUEST_ABI nt_RtlCopyUnicodeString(nt_unicode_str* dst,
                                                  const nt_unicode_str* src) {
  if (!dst) return;
  if (!src || !src->buffer || src->length == 0) {
    dst->length = 0;
    return;
  }
  if (!dst->buffer || dst->max_length == 0) {
    dst->length = 0;
    return;
  }
  u16 copy = src->length < dst->max_length ? src->length : dst->max_length;
  copy &= (u16)~1u;
  memcpy(dst->buffer, src->buffer, copy);
  dst->length = copy;
  if ((u32)copy + 2u <= (u32)dst->max_length) {
    dst->buffer[copy / 2u] = 0;
  }
}

static u8 TRT_GUEST_ABI nt_RtlCreateUnicodeString(nt_unicode_str* dst, const u16* src) {
  if (!dst) return 0u;
  if (!src) {
    dst->length = 0;
    dst->max_length = 0;
    dst->buffer = nullptr;
    return 1u;
  }
  size_t n = 0;
  while (src[n] && n < 0x7FFEu) ++n;
  const u32 bytes = (u32)((n + 1u) * 2u);
  u16* buf = (u16*)malloc(bytes);
  if (!buf) return 0u;
  memcpy(buf, src, n * 2u);
  buf[n] = 0;
  nt_str_track(buf);
  dst->buffer = buf;
  dst->length = (u16)(n * 2u);
  dst->max_length = (u16)bytes;
  return 1u;
}

static u16 TRT_GUEST_ABI nt_RtlUpcaseUnicodeChar(u16 c) {
  if (c >= 'a' && c <= 'z') return (u16)(c - 32u);
  if (c >= 0x00E0u && c <= 0x00FEu && c != 0x00F7u) return (u16)(c - 32u);
  return c;
}

static u16 TRT_GUEST_ABI nt_RtlDowncaseUnicodeChar(u16 c) {
  if (c >= 'A' && c <= 'Z') return (u16)(c + 32u);
  if (c >= 0x00C0u && c <= 0x00DEu && c != 0x00D7u) return (u16)(c + 32u);
  return c;
}

static u32 TRT_GUEST_ABI nt_RtlUpcaseUnicodeString(nt_unicode_str* dst,
                                                   const nt_unicode_str* src,
                                                   u8 allocate) {
  if (!dst || !src) return k_status_invalid_parameter;
  const u32 n = src->length / 2u;
  if (allocate) {
    u16* buf = (u16*)malloc((n + 1u) * 2u);
    if (!buf) return 0xC0000017u;
    for (u32 i = 0; i < n; ++i) buf[i] = nt_RtlUpcaseUnicodeChar(src->buffer[i]);
    buf[n] = 0;
    nt_str_track(buf);
    dst->buffer = buf;
    dst->length = (u16)(n * 2u);
    dst->max_length = (u16)((n + 1u) * 2u);
    return k_status_ok;
  }
  if (!dst->buffer || dst->max_length < src->length) return k_status_buffer_overflow;
  for (u32 i = 0; i < n; ++i) dst->buffer[i] = nt_RtlUpcaseUnicodeChar(src->buffer[i]);
  dst->length = src->length;
  return k_status_ok;
}

static u32 TRT_GUEST_ABI nt_RtlDowncaseUnicodeString(nt_unicode_str* dst,
                                                     const nt_unicode_str* src,
                                                     u8 allocate) {
  if (!dst || !src) return k_status_invalid_parameter;
  const u32 n = src->length / 2u;
  if (allocate) {
    u16* buf = (u16*)malloc((n + 1u) * 2u);
    if (!buf) return 0xC0000017u;
    for (u32 i = 0; i < n; ++i) buf[i] = nt_RtlDowncaseUnicodeChar(src->buffer[i]);
    buf[n] = 0;
    nt_str_track(buf);
    dst->buffer = buf;
    dst->length = (u16)(n * 2u);
    dst->max_length = (u16)((n + 1u) * 2u);
    return k_status_ok;
  }
  if (!dst->buffer || dst->max_length < src->length) return k_status_buffer_overflow;
  for (u32 i = 0; i < n; ++i) dst->buffer[i] = nt_RtlDowncaseUnicodeChar(src->buffer[i]);
  dst->length = src->length;
  return k_status_ok;
}

static bool is_path_sep(u16 c) { return c == '\\' || c == '/'; }

static u32 TRT_GUEST_ABI nt_RtlDetermineDosPathNameType_U(const u16* path) {
  if (!path || !path[0]) return 5u;
  if (is_path_sep(path[0])) {
    if (is_path_sep(path[1])) {
      if (path[2] == '.' || path[2] == '?') {
        if (is_path_sep(path[3])) return 6u;
        if (!path[3]) return 7u;
      }
      return 1u;
    }
    return 4u;
  }
  if (((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z')) &&
      path[1] == ':') {
    return is_path_sep(path[2]) ? 2u : 3u;
  }
  return 5u;
}

static u32 TRT_GUEST_ABI nt_RtlDosPathNameToNtPathName_U_WithStatus(
    const u16* dos_name, nt_unicode_str* nt_name, u16** part_name, void* relative_name) {
  if (!dos_name || !dos_name[0] || !nt_name) return k_status_object_name_invalid;
  if (relative_name) {
    memset(relative_name, 0, 32);
  }
  std::vector<u16> norm;
  for (const u16* p = dos_name; *p; ++p) {
    norm.push_back(*p == '/' ? (u16)'\\' : *p);
  }
  std::vector<u16> out;
  auto push_ascii = [&](const char* s) {
    while (*s) out.push_back((u16)(u8)*s++);
  };
  const size_t n = norm.size();
  if (n >= 4 && norm[0] == '\\' && norm[1] == '\\' &&
      (norm[2] == '?' || norm[2] == '.') && norm[3] == '\\') {
    push_ascii("\\??\\");
    out.insert(out.end(), norm.begin() + 4, norm.end());
  } else if (n >= 4 && norm[0] == '\\' && norm[1] == '?' && norm[2] == '?' && norm[3] == '\\') {
    out.insert(out.end(), norm.begin(), norm.end());
  } else if (n >= 2 && norm[0] == '\\' && norm[1] == '\\') {
    push_ascii("\\??\\UNC\\");
    out.insert(out.end(), norm.begin() + 2, norm.end());
  } else if (n >= 2 && ((norm[0] >= 'A' && norm[0] <= 'Z') ||
                        (norm[0] >= 'a' && norm[0] <= 'z')) && norm[1] == ':') {
    push_ascii("\\??\\");
    out.insert(out.end(), norm.begin(), norm.end());
  } else if (n >= 1 && norm[0] == '\\') {
    push_ascii("\\??\\C:");
    out.insert(out.end(), norm.begin(), norm.end());
  } else {
    push_ascii("\\??\\C:\\");
    out.insert(out.end(), norm.begin(), norm.end());
  }
  if (out.size() > 0x7FFEu) return 0xC0000106u;
  const u32 bytes = (u32)((out.size() + 1u) * 2u);
  u16* buf = (u16*)malloc(bytes);
  if (!buf) return 0xC0000017u;
  memcpy(buf, out.data(), out.size() * 2u);
  buf[out.size()] = 0;
  nt_str_track(buf);
  nt_name->buffer = buf;
  nt_name->length = (u16)(out.size() * 2u);
  nt_name->max_length = (u16)bytes;
  if (part_name) {
    u16* last_sep = nullptr;
    for (size_t i = 0; i < out.size(); ++i) {
      if (buf[i] == '\\') last_sep = &buf[i];
    }
    *part_name = (last_sep && last_sep[1] != 0) ? (last_sep + 1) : nullptr;
  }
  return k_status_ok;
}

static u8 TRT_GUEST_ABI nt_RtlDosPathNameToNtPathName_U(
    const u16* dos_name, nt_unicode_str* nt_name, u16** part_name, void* relative_name) {
  return nt_RtlDosPathNameToNtPathName_U_WithStatus(dos_name, nt_name, part_name,
                                                    relative_name) == k_status_ok ? 1u : 0u;
}

// ---- GUID String Formatting & Parsing ----

struct nt_guid {
  u32 data1;
  u16 data2;
  u16 data3;
  u8  data4[8];
};

static u32 TRT_GUEST_ABI nt_RtlStringFromGUID(const void* guid_ptr, nt_unicode_str* str) {
  if (!guid_ptr || !str) return k_status_invalid_parameter;
  const auto* g = (const nt_guid*)guid_ptr;
  char ascii[40];
  snprintf(ascii, sizeof(ascii),
           "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
           g->data1, g->data2, g->data3,
           g->data4[0], g->data4[1], g->data4[2], g->data4[3],
           g->data4[4], g->data4[5], g->data4[6], g->data4[7]);
  u16* buf = (u16*)malloc(39u * 2u);
  if (!buf) return 0xC0000017u;
  for (int i = 0; i < 38; ++i) buf[i] = (u16)(u8)ascii[i];
  buf[38] = 0;
  nt_str_track(buf);
  str->buffer = buf;
  str->length = 38u * 2u;
  str->max_length = 39u * 2u;
  return k_status_ok;
}

static int hex_val(u16 c) {
  if (c >= '0' && c <= '9') return (int)(c - '0');
  if (c >= 'a' && c <= 'f') return (int)(c - 'a' + 10);
  if (c >= 'A' && c <= 'F') return (int)(c - 'A' + 10);
  return -1;
}

static bool parse_hex(const u16* s, int digits, u32* out) {
  u32 v = 0;
  for (int i = 0; i < digits; ++i) {
    int d = hex_val(s[i]);
    if (d < 0) return false;
    v = (v << 4) | (u32)d;
  }
  *out = v;
  return true;
}

static u32 TRT_GUEST_ABI nt_RtlGUIDFromString(const nt_unicode_str* str, void* guid_ptr) {
  if (!str || !str->buffer || !guid_ptr || str->length != 38u * 2u) {
    return k_status_invalid_parameter;
  }
  const u16* s = str->buffer;
  if (s[0] != '{' || s[9] != '-' || s[14] != '-' || s[19] != '-' ||
      s[24] != '-' || s[37] != '}') {
    return k_status_invalid_parameter;
  }
  u32 d1 = 0, d2 = 0, d3 = 0;
  if (!parse_hex(s + 1, 8, &d1) || !parse_hex(s + 10, 4, &d2) ||
      !parse_hex(s + 15, 4, &d3)) {
    return k_status_invalid_parameter;
  }
  nt_guid g{};
  g.data1 = d1;
  g.data2 = (u16)d2;
  g.data3 = (u16)d3;
  const int offs[8] = {20, 22, 25, 27, 29, 31, 33, 35};
  for (int i = 0; i < 8; ++i) {
    u32 b = 0;
    if (!parse_hex(s + offs[i], 2, &b)) return k_status_invalid_parameter;
    g.data4[i] = (u8)b;
  }
  memcpy(guid_ptr, &g, sizeof(g));
  return k_status_ok;
}

// ---- CRC32, PRNG, Version, Heap, Wine compat ----

static u32 TRT_GUEST_ABI nt_RtlComputeCrc32(u32 initial, const u8* data, u32 length) {
  if (!data || !length) return initial;
  u32 crc = ~initial;
  for (u32 i = 0; i < length; ++i) {
    crc ^= data[i];
    for (int b = 0; b < 8; ++b) {
      crc = (crc >> 1) ^ (0xEDB88320u & (u32)(-(i32)(crc & 1u)));
    }
  }
  return ~crc;
}

static u32 TRT_GUEST_ABI nt_RtlRandom(u32* seed) {
  if (!seed) return 0u;
  const u64 next = ((u64)(*seed) * 0x7FFFFFEDULL + 0x7FFFFFC3ULL) % 0x7FFFFFFFULL;
  *seed = (u32)next;
  return (u32)next;
}

static u32 TRT_GUEST_ABI nt_RtlRandomEx(u32* seed) {
  return nt_RtlRandom(seed);
}

static void TRT_GUEST_ABI nt_RtlGetNtVersionNumbers(u32* major, u32* minor, u32* build) {
  if (major) *major = 10u;
  if (minor) *minor = 0u;
  if (build) *build = 0xF0000000u | 19045u;
}

static u32 TRT_GUEST_ABI nt_RtlNtStatusToDosErrorNoTeb(u32 status) {
  return trt_ntstatus_to_dos_error(status);
}

static void* TRT_GUEST_ABI nt_RtlAllocateHeap(void* heap, u32 flags, u64 size) {
  return trt_HeapAlloc(heap ? heap : trt_GetProcessHeap(), flags, size);
}
static u8 TRT_GUEST_ABI nt_RtlFreeHeap(void* heap, u32 flags, void* ptr) {
  return trt_HeapFree(heap ? heap : trt_GetProcessHeap(), flags, ptr) ? 1u : 0u;
}
static void* TRT_GUEST_ABI nt_RtlReAllocateHeap(void* heap, u32 flags, void* ptr, u64 size) {
  return trt_HeapReAlloc(heap ? heap : trt_GetProcessHeap(), flags, ptr, size);
}
static u64 TRT_GUEST_ABI nt_RtlSizeHeap(void* heap, u32 flags, void* ptr) {
  return trt_HeapSize(heap ? heap : trt_GetProcessHeap(), flags, ptr);
}
static void* TRT_GUEST_ABI nt_RtlCreateHeap(u32 flags, void* base, u64 reserve,
                                            u64 commit, void* lock, void* params) {
  (void)base; (void)lock; (void)params;
  return trt_HeapCreate(flags, commit, reserve);
}
static void* TRT_GUEST_ABI nt_RtlDestroyHeap(void* heap) {
  (void)heap;
  return nullptr;
}

static const char* TRT_GUEST_ABI nt_wine_get_build_id(void) {
  return "tiramisu-wine-9.0";
}

static void TRT_GUEST_ABI nt_wine_get_host_version(const char** sysname,
                                                   const char** release) {
  if (sysname) *sysname = "Windows";
  if (release) *release = "10.0.19045";
}

} // namespace

void trt_ntdll_trace_ldr(const char* module, const char* symbol, u32 ordinal, u32 status) {
  if (!status && (g_ldr_successes.load(std::memory_order_relaxed) >= 48 ||
      g_ldr_successes.fetch_add(1, std::memory_order_relaxed) >= 48)) return;
  char ordinal_name[16];
  if (!symbol) snprintf(ordinal_name, sizeof(ordinal_name), "#%u", ordinal);
  char line[300];
  snprintf(line, sizeof(line), "ntdll: LdrGetProcedureAddress(%.64s!%.160s) -> 0x%08x",
           module ? module : "?", symbol ? symbol : ordinal_name, status);
  trt_core_log(line);
}

void trt_ntdll_reset_ldr_trace(void) {
  g_ldr_successes.store(0, std::memory_order_relaxed);
}

// .242 DIAG: NTALLOC accessors for VIDEO-SAMPLE (vk_backend.hpp).
unsigned long long trt_ntalloc_calls(void) {
  return g_ntalloc242_calls.load(std::memory_order_relaxed);
}
unsigned long long trt_ntalloc_bytes(void) {
  return g_ntalloc242_bytes.load(std::memory_order_relaxed);
}

int trt_bridge_register_ntdll(void) {
  static const trt_named_fn k_fns[] = {
      {"RtlCaptureContext", (void*)&trt_RtlCaptureContext},
      {"RtlRestoreContext", (void*)&trt_RtlRestoreContext},
      {"NtContinue", (void*)&trt_NtContinue},
      {"ZwContinue", (void*)&trt_NtContinue},
      {"RtlRaiseException", (void*)&trt_RtlRaiseException},
      {"RtlLookupFunctionEntry", (void*)&trt_RtlLookupFunctionEntry},
      {"RtlVirtualUnwind", (void*)&trt_RtlVirtualUnwind},
      {"RtlPcToFileHeader", (void*)&trt_RtlPcToFileHeader},
      {"RtlAddFunctionTable", (void*)&trt_RtlAddFunctionTable},
      {"RtlAddGrowableFunctionTable", (void*)&nt_RtlAddGrowableFunctionTable},
      {"RtlDeleteGrowableFunctionTable", (void*)&nt_RtlDeleteGrowableFunctionTable},
      {"RtlGrowFunctionTable", (void*)&nt_RtlGrowFunctionTable},
      {"RtlWaitOnAddress", (void*)&nt_RtlWaitOnAddress},
      {"RtlWakeAddressSingle", (void*)&nt_RtlWakeAddressSingle},
      {"RtlWakeAddressAll", (void*)&nt_RtlWakeAddressAll},
      {"RtlCaptureStackBackTrace", (void*)&nt_RtlCaptureStackBackTrace},
      {"RtlDeleteFunctionTable", (void*)&trt_RtlDeleteFunctionTable},
      {"RtlUnwind", (void*)&trt_RtlUnwind},
      {"RtlUnwindEx", (void*)&trt_RtlUnwindEx},
      {"RtlNtStatusToDosError", (void*)&nt_RtlNtStatusToDosError},
      {"RtlGetVersion", (void*)&nt_RtlGetVersion},
      {"ApiSetQueryApiSetPresence", (void*)&trt_ApiSetQueryApiSetPresence},
      {"ApiSetQueryApiSetPresenceEx", (void*)&trt_ApiSetQueryApiSetPresenceEx},
      {"LdrGetProcedureAddress", (void*)&nt_LdrGetProcedureAddress},
      {"wine_get_version", (void*)&nt_wine_get_version},
      {"RtlVerifyVersionInfo", (void*)&nt_RtlVerifyVersionInfo},
      {"VerSetConditionMask", (void*)&trt_VerSetConditionMask},
      {"RtlGetDeviceFamilyInfoEnum", (void*)&nt_RtlGetDeviceFamilyInfoEnum},
      {"RtlInitAnsiString", (void*)&nt_RtlInitAnsiString},
      {"RtlInitUnicodeString", (void*)&nt_RtlInitUnicodeString},
      {"RtlAnsiStringToUnicodeString", (void*)&nt_RtlAnsiStringToUnicodeString},
      {"RtlUnicodeStringToAnsiString", (void*)&nt_RtlUnicodeStringToAnsiString},
      {"RtlFreeUnicodeString", (void*)&nt_RtlFreeUnicodeString},
      {"RtlFreeAnsiString", (void*)&nt_RtlFreeAnsiString},
      {"RtlFreeOemString", (void*)&nt_RtlFreeAnsiString},
      {"RtlCompareUnicodeString", (void*)&nt_RtlCompareUnicodeString},
      {"RtlEqualUnicodeString", (void*)&nt_RtlEqualUnicodeString},
      {"RtlGetLastWin32Error", (void*)&nt_RtlGetLastWin32Error},
      {"RtlSetLastWin32Error", (void*)&nt_RtlSetLastWin32Error},
      {"RtlFormatCurrentUserKeyPath",
       (void*)&nt_RtlFormatCurrentUserKeyPath},
      {"RtlGetLastNtStatus", (void*)&nt_RtlGetLastNtStatus},
      {"NtAllocateVirtualMemory", (void*)&nt_NtAllocateVirtualMemory},
      {"NtAllocateVirtualMemoryEx", (void*)&nt_NtAllocateVirtualMemoryEx},
      {"NtFreeVirtualMemory", (void*)&nt_NtFreeVirtualMemory},
      {"NtProtectVirtualMemory", (void*)&nt_NtProtectVirtualMemory},
      {"NtClose", (void*)&nt_NtClose},
      {"NtQueryObject", (void*)&nt_NtQueryObject},
      {"ZwQueryObject", (void*)&nt_NtQueryObject},
      {"NtSetInformationObject", (void*)&nt_NtSetInformationObject},
      {"ZwSetInformationObject", (void*)&nt_NtSetInformationObject},
      {"NtQueryInformationFile", (void*)&nt_NtQueryInformationFile},
      {"NtQueryDirectoryFile", (void*)&nt_NtQueryDirectoryFile},
      {"ZwQueryDirectoryFile", (void*)&nt_NtQueryDirectoryFile},
      {"NtQueryDirectoryFileEx", (void*)&nt_NtQueryDirectoryFileEx},
      {"ZwQueryDirectoryFileEx", (void*)&nt_NtQueryDirectoryFileEx},
      {"NtWriteFile", (void*)&nt_NtWriteFile},
      {"NtCreateFile", (void*)&nt_NtCreateFile},
      {"NtOpenFile", (void*)&nt_NtOpenFile},
      {"ZwOpenFile", (void*)&nt_NtOpenFile},
      {"NtReadFile", (void*)&nt_NtReadFile},
      {"NtCancelIoFileEx", (void*)&nt_NtCancelIoFileEx},
      {"ZwCancelIoFileEx", (void*)&nt_NtCancelIoFileEx},
      {"NtDeviceIoControlFile", (void*)&nt_NtDeviceIoControlFile},
      {"ZwDeviceIoControlFile", (void*)&nt_NtDeviceIoControlFile},
      {"NtCreateNamedPipeFile", (void*)&nt_NtCreateNamedPipeFile},
      {"ZwCreateNamedPipeFile", (void*)&nt_NtCreateNamedPipeFile},
      {"NtCreateEvent", (void*)&nt_NtCreateEvent},
      {"NtSetEvent", (void*)&nt_NtSetEvent},
      {"NtWaitForSingleObject", (void*)&nt_NtWaitForSingleObject},
      {"NtSignalAndWaitForSingleObject",
       (void*)&nt_NtSignalAndWaitForSingleObject},
      {"NtQuerySystemInformation", (void*)&nt_NtQuerySystemInformation},
      {"NtQueryInformationProcess", (void*)&nt_NtQueryInformationProcess},
      {"NtSetInformationThread", (void*)&nt_NtSetInformationThread},
      {"ZwSetInformationThread", (void*)&nt_NtSetInformationThread},
      {"NtQueryVirtualMemory", (void*)&nt_NtQueryVirtualMemory},
      {"RaiseFailFastException", (void*)&nt_RaiseFailFastException},
      {"RtlExitUserProcess", (void*)&nt_RtlExitUserProcess},
      {"NtTerminateProcess", (void*)&nt_NtTerminateProcess},
      {"ZwTerminateProcess", (void*)&nt_NtTerminateProcess},
      {"EtwEventRegister", (void*)&nt_EtwEventRegister},
      {"EtwEventUnregister", (void*)&nt_EtwEventUnregister},
      {"EtwEventWrite", (void*)&nt_EtwEventWrite},
      {"EtwEventWriteEx", (void*)&nt_EtwEventWriteEx},
      {"EtwEventWriteTransfer", (void*)&nt_EtwEventWriteTransfer},
      {"EtwEventWriteString", (void*)&nt_EtwEventWriteString},
      {"EtwEventSetInformation", (void*)&nt_EtwEventSetInformation},
      {"EtwEventEnabled", (void*)&nt_EtwEventEnabled},
      {"EtwEventActivityIdControl", (void*)&nt_EtwEventActivityIdControl},
      // Aliases for advapi32 Event* via api-ms-win-eventing-provider
      {"EventRegister", (void*)&nt_EtwEventRegister},
      {"EventUnregister", (void*)&nt_EtwEventUnregister},
      {"EventWrite", (void*)&nt_EtwEventWrite},
      {"EventWriteEx", (void*)&nt_EtwEventWriteEx},
      {"EventWriteTransfer", (void*)&nt_EtwEventWriteTransfer},
      {"EventWriteString", (void*)&nt_EtwEventWriteString},
      {"EventSetInformation", (void*)&nt_EtwEventSetInformation},
      {"EventEnabled", (void*)&nt_EtwEventEnabled},
      {"EventActivityIdControl", (void*)&nt_EtwEventActivityIdControl},
      // Missing Zw* aliases for existing Nt* exports
      {"ZwClose", (void*)&nt_NtClose},
      {"ZwCreateEvent", (void*)&nt_NtCreateEvent},
      {"ZwSetEvent", (void*)&nt_NtSetEvent},
      {"ZwWaitForSingleObject", (void*)&nt_NtWaitForSingleObject},
      {"ZwSignalAndWaitForSingleObject", (void*)&nt_NtSignalAndWaitForSingleObject},
      {"ZwCreateFile", (void*)&nt_NtCreateFile},
      {"ZwReadFile", (void*)&nt_NtReadFile},
      {"ZwWriteFile", (void*)&nt_NtWriteFile},
      {"ZwQueryInformationFile", (void*)&nt_NtQueryInformationFile},
      {"ZwQuerySystemInformation", (void*)&nt_NtQuerySystemInformation},
      {"ZwQueryInformationProcess", (void*)&nt_NtQueryInformationProcess},
      {"ZwQueryVirtualMemory", (void*)&nt_NtQueryVirtualMemory},
      {"ZwAllocateVirtualMemory", (void*)&nt_NtAllocateVirtualMemory},
      {"ZwAllocateVirtualMemoryEx", (void*)&nt_NtAllocateVirtualMemoryEx},
      {"ZwFreeVirtualMemory", (void*)&nt_NtFreeVirtualMemory},
      {"ZwProtectVirtualMemory", (void*)&nt_NtProtectVirtualMemory},
      // Events, Mutants, Semaphores, Multi-object wait
      {"NtOpenEvent", (void*)&nt_NtOpenEvent},
      {"ZwOpenEvent", (void*)&nt_NtOpenEvent},
      {"NtResetEvent", (void*)&nt_NtResetEvent},
      {"ZwResetEvent", (void*)&nt_NtResetEvent},
      {"NtClearEvent", (void*)&nt_NtClearEvent},
      {"ZwClearEvent", (void*)&nt_NtClearEvent},
      {"NtPulseEvent", (void*)&nt_NtPulseEvent},
      {"ZwPulseEvent", (void*)&nt_NtPulseEvent},
      {"NtQueryEvent", (void*)&nt_NtQueryEvent},
      {"ZwQueryEvent", (void*)&nt_NtQueryEvent},
      {"NtCreateMutant", (void*)&nt_NtCreateMutant},
      {"ZwCreateMutant", (void*)&nt_NtCreateMutant},
      {"NtOpenMutant", (void*)&nt_NtOpenMutant},
      {"ZwOpenMutant", (void*)&nt_NtOpenMutant},
      {"NtReleaseMutant", (void*)&nt_NtReleaseMutant},
      {"ZwReleaseMutant", (void*)&nt_NtReleaseMutant},
      {"NtCreateSemaphore", (void*)&nt_NtCreateSemaphore},
      {"ZwCreateSemaphore", (void*)&nt_NtCreateSemaphore},
      {"NtOpenSemaphore", (void*)&nt_NtOpenSemaphore},
      {"ZwOpenSemaphore", (void*)&nt_NtOpenSemaphore},
      {"NtReleaseSemaphore", (void*)&nt_NtReleaseSemaphore},
      {"ZwReleaseSemaphore", (void*)&nt_NtReleaseSemaphore},
      {"NtWaitForMultipleObjects", (void*)&nt_NtWaitForMultipleObjects},
      {"ZwWaitForMultipleObjects", (void*)&nt_NtWaitForMultipleObjects},
      // Keyed Events
      {"NtCreateKeyedEvent", (void*)&nt_NtCreateKeyedEvent},
      {"ZwCreateKeyedEvent", (void*)&nt_NtCreateKeyedEvent},
      {"NtOpenKeyedEvent", (void*)&nt_NtOpenKeyedEvent},
      {"ZwOpenKeyedEvent", (void*)&nt_NtOpenKeyedEvent},
      {"NtWaitForKeyedEvent", (void*)&nt_NtWaitForKeyedEvent},
      {"ZwWaitForKeyedEvent", (void*)&nt_NtWaitForKeyedEvent},
      {"NtReleaseKeyedEvent", (void*)&nt_NtReleaseKeyedEvent},
      {"ZwReleaseKeyedEvent", (void*)&nt_NtReleaseKeyedEvent},
      // RTL SRWLock, ConditionVariable, CriticalSection, RunOnce
      {"RtlInitializeSRWLock", (void*)&nt_RtlInitializeSRWLock},
      {"RtlAcquireSRWLockExclusive", (void*)&nt_RtlAcquireSRWLockExclusive},
      {"RtlAcquireSRWLockShared", (void*)&nt_RtlAcquireSRWLockShared},
      {"RtlReleaseSRWLockExclusive", (void*)&nt_RtlReleaseSRWLockExclusive},
      {"RtlReleaseSRWLockShared", (void*)&nt_RtlReleaseSRWLockShared},
      {"RtlTryAcquireSRWLockExclusive", (void*)&nt_RtlTryAcquireSRWLockExclusive},
      {"RtlTryAcquireSRWLockShared", (void*)&nt_RtlTryAcquireSRWLockShared},
      {"RtlInitializeConditionVariable", (void*)&nt_RtlInitializeConditionVariable},
      {"RtlSleepConditionVariableSRW", (void*)&nt_RtlSleepConditionVariableSRW},
      {"RtlSleepConditionVariableCS", (void*)&nt_RtlSleepConditionVariableCS},
      {"RtlWakeConditionVariable", (void*)&nt_RtlWakeConditionVariable},
      {"RtlWakeAllConditionVariable", (void*)&nt_RtlWakeAllConditionVariable},
      {"RtlInitBarrier", (void*)&nt_RtlInitBarrier},
      {"RtlBarrier", (void*)&nt_RtlBarrier},
      {"RtlDeleteBarrier", (void*)&nt_RtlDeleteBarrier},
      {"RtlInitializeSListHead", (void*)&nt_RtlInitializeSListHead},
      {"RtlFirstEntrySList", (void*)&nt_RtlFirstEntrySList},
      {"RtlInterlockedPushEntrySList", (void*)&nt_RtlInterlockedPushEntrySList},
      {"RtlInterlockedPopEntrySList", (void*)&nt_RtlInterlockedPopEntrySList},
      {"RtlInterlockedFlushSList", (void*)&nt_RtlInterlockedFlushSList},
      {"RtlQueryDepthSList", (void*)&nt_RtlQueryDepthSList},
      {"RtlInterlockedPushListSList", (void*)&nt_RtlInterlockedPushListSList},
      {"RtlInterlockedPushListSListEx", (void*)&nt_RtlInterlockedPushListSListEx},
      {"RtlInitializeCriticalSection", (void*)&nt_RtlInitializeCriticalSection},
      {"RtlInitializeCriticalSectionAndSpinCount", (void*)&nt_RtlInitializeCriticalSectionAndSpinCount},
      {"RtlInitializeCriticalSectionEx", (void*)&nt_RtlInitializeCriticalSectionEx},
      {"RtlEnterCriticalSection", (void*)&nt_RtlEnterCriticalSection},
      {"RtlTryEnterCriticalSection", (void*)&nt_RtlTryEnterCriticalSection},
      {"RtlLeaveCriticalSection", (void*)&nt_RtlLeaveCriticalSection},
      {"RtlDeleteCriticalSection", (void*)&nt_RtlDeleteCriticalSection},
      {"RtlRunOnceInitialize", (void*)&nt_RtlRunOnceInitialize},
      {"RtlRunOnceBeginInitialize", (void*)&nt_RtlRunOnceBeginInitialize},
      {"RtlRunOnceComplete", (void*)&nt_RtlRunOnceComplete},
      {"RtlRunOnceExecuteOnce", (void*)&nt_RtlRunOnceExecuteOnce},
      // Timing, Delay, Yield, QPC
      {"NtDelayExecution", (void*)&nt_NtDelayExecution},
      {"ZwDelayExecution", (void*)&nt_NtDelayExecution},
      {"NtYieldExecution", (void*)&nt_NtYieldExecution},
      {"ZwYieldExecution", (void*)&nt_NtYieldExecution},
      {"NtQueryPerformanceCounter", (void*)&nt_NtQueryPerformanceCounter},
      {"ZwQueryPerformanceCounter", (void*)&nt_NtQueryPerformanceCounter},
      {"RtlQueryPerformanceCounter", (void*)&nt_RtlQueryPerformanceCounter},
      {"RtlQueryPerformanceFrequency", (void*)&nt_RtlQueryPerformanceFrequency},
      {"NtQuerySystemTime", (void*)&nt_NtQuerySystemTime},
      {"ZwQuerySystemTime", (void*)&nt_NtQuerySystemTime},
      {"RtlGetSystemTimePrecise", (void*)&nt_RtlGetSystemTimePrecise},
      // Sections / Virtual Memory Mapping
      {"NtCreateSection", (void*)&nt_NtCreateSection},
      {"ZwCreateSection", (void*)&nt_NtCreateSection},
      {"NtOpenSection", (void*)&nt_NtOpenSection},
      {"ZwOpenSection", (void*)&nt_NtOpenSection},
      {"NtMapViewOfSection", (void*)&nt_NtMapViewOfSection},
      {"ZwMapViewOfSection", (void*)&nt_NtMapViewOfSection},
      {"NtUnmapViewOfSection", (void*)&nt_NtUnmapViewOfSection},
      {"ZwUnmapViewOfSection", (void*)&nt_NtUnmapViewOfSection},
      {"NtFlushVirtualMemory", (void*)&nt_NtFlushVirtualMemory},
      {"ZwFlushVirtualMemory", (void*)&nt_NtFlushVirtualMemory},
      // Thread & File Info / Flush
      {"NtQueryInformationThread", (void*)&nt_NtQueryInformationThread},
      {"ZwQueryInformationThread", (void*)&nt_NtQueryInformationThread},
      {"NtSetInformationFile", (void*)&nt_NtSetInformationFile},
      {"ZwSetInformationFile", (void*)&nt_NtSetInformationFile},
      {"NtFlushBuffersFile", (void*)&nt_NtFlushBuffersFile},
      {"ZwFlushBuffersFile", (void*)&nt_NtFlushBuffersFile},
      // RTL Strings, Paths, GUID, CRC32, PRNG, Heap, Version, Wine compat
      {"RtlInitUnicodeStringEx", (void*)&nt_RtlInitUnicodeStringEx},
      {"RtlAppendUnicodeToString", (void*)&nt_RtlAppendUnicodeToString},
      {"RtlAppendUnicodeStringToString", (void*)&nt_RtlAppendUnicodeStringToString},
      {"RtlCopyUnicodeString", (void*)&nt_RtlCopyUnicodeString},
      {"RtlCreateUnicodeString", (void*)&nt_RtlCreateUnicodeString},
      {"RtlUpcaseUnicodeChar", (void*)&nt_RtlUpcaseUnicodeChar},
      {"RtlDowncaseUnicodeChar", (void*)&nt_RtlDowncaseUnicodeChar},
      {"RtlUpcaseUnicodeString", (void*)&nt_RtlUpcaseUnicodeString},
      {"RtlDowncaseUnicodeString", (void*)&nt_RtlDowncaseUnicodeString},
      {"RtlDetermineDosPathNameType_U", (void*)&nt_RtlDetermineDosPathNameType_U},
      {"RtlDosPathNameToNtPathName_U", (void*)&nt_RtlDosPathNameToNtPathName_U},
      {"RtlDosPathNameToNtPathName_U_WithStatus", (void*)&nt_RtlDosPathNameToNtPathName_U_WithStatus},
      {"RtlStringFromGUID", (void*)&nt_RtlStringFromGUID},
      {"RtlGUIDFromString", (void*)&nt_RtlGUIDFromString},
      {"RtlComputeCrc32", (void*)&nt_RtlComputeCrc32},
      {"RtlRandom", (void*)&nt_RtlRandom},
      {"RtlRandomEx", (void*)&nt_RtlRandomEx},
      {"RtlGetNtVersionNumbers", (void*)&nt_RtlGetNtVersionNumbers},
      {"RtlNtStatusToDosErrorNoTeb", (void*)&nt_RtlNtStatusToDosErrorNoTeb},
      {"RtlAllocateHeap", (void*)&nt_RtlAllocateHeap},
      {"RtlFreeHeap", (void*)&nt_RtlFreeHeap},
      {"RtlReAllocateHeap", (void*)&nt_RtlReAllocateHeap},
      {"RtlSizeHeap", (void*)&nt_RtlSizeHeap},
      {"RtlCreateHeap", (void*)&nt_RtlCreateHeap},
      {"RtlDestroyHeap", (void*)&nt_RtlDestroyHeap},
      {"wine_get_build_id", (void*)&nt_wine_get_build_id},
      {"wine_get_host_version", (void*)&nt_wine_get_host_version},
  };
  trt_module_register("ntdll.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  return 0;
}

} // extern "C"
