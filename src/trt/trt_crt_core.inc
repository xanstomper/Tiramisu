// trt_crt_core.inc — shared CRT core for the Wine-port "having" engine.
//
// This file is #included by src/trt/bridge_msvcrt.cpp (one TU, so it can use
// that file's statics/globals). It DEFINES the trt_crt_* functions declared in
// src/trt/bridge_msvcrt.h — the single shared implementation used by BOTH
// lanes: the PE64 bridge tables (bridge_msvcrt.cpp crt_* wrappers) and the
// PE32 trap lane (x86_bridge.cpp special_import helpers). One implementation,
// two calling conventions; never duplicate a function for the two lanes.
//
// Wine-ported logic follows Wine dlls/msvcrt (wine-mirror/wine @ 42c95e676ec8,
// Release 12.0-rc1, 2026-12-04) as noted per function. Where a proven Tiramisu
// implementation already existed in git history, it was ported from there
// instead (format_ms_vsnprintf / sscanf_impl) — same behavior, new interface.
// Attribution: see THIRD-PARTY.md (Wine, LGPL-2.1).
//
// POSIX->UWP mapping (design doc ~/workspace/wine-port-design.md section 3):
// Unix fds -> the bridge's fd layer (host fds only, never exposed to guests);
// FILE* -> host FILE* via the slot layer in bridge_msvcrt.cpp; pthreads ->
// SRWLOCK/CRITICAL_SECTION (not needed here — these functions are
// thread-local or lock-free); errno -> t_msvcrt_errno (per-context TLS);
// locale -> the bridge's _timezone/_tzname globals; signals -> none used.
// Unmappable POSIX deps (raise, _spawn, full setlocale) are NOT implemented
// here — they are excluded, not stubbed.

// ---- civil calendar math (Hinnant's algorithms; public-domain math) --------
// Used by trt_crt_gmtime64_fill / trt_crt_localtime64_fill so time conversion
// never depends on host tzfile/localtime_r. Works for any i64 seconds value.
static i64 trt_crt_floor_div(i64 a, i64 b) {  // b > 0
  i64 q = a / b;
  if ((a % b != 0) && (a < 0)) --q;
  return q;
}
static i64 trt_crt_days_from_civil(i64 y, u32 m, u32 d) {
  y -= (m <= 2) ? 1 : 0;
  const i64 era = trt_crt_floor_div(y, 400);
  const u64 yoe = (u64)(y - era * 400);                       // [0, 399]
  const i64 mp_adj = (m > 2) ? (i64)m - 3 : (i64)m + 9;  // Mar=0 .. Feb=11
  const u64 doy = (u64)((153 * mp_adj + 2) / 5 + (i64)d - 1);
  const u64 doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (i64)doe - 719468;
}
static void trt_crt_civil_from_days(i64 z, i32* y_out, u32* m_out, u32* d_out,
                                    i32* yday_out, i32* wday_out) {
  z += 719468;
  const i64 era = trt_crt_floor_div(z, 146097);
  const u64 doe = (u64)(z - era * 146097);                   // [0, 146096]
  const u64 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const i64 y = (i64)yoe + era * 400;
  const u64 doy = doe - (365 * yoe + yoe / 4 - yoe / 100);   // [0, 365]
  const u64 mp = (5 * doy + 2) / 153;                        // [0, 11]
  const u64 d = doy - (153 * mp + 2) / 5 + 1;                // [1, 31]
  const u64 m = (mp < 10) ? mp + 3 : mp - 9;                 // [1, 12]
  const i64 yy = (m <= 2) ? y + 1 : y;
  if (y_out) *y_out = (i32)yy;
  if (m_out) *m_out = (u32)m;
  if (d_out) *d_out = (u32)d;
  if (yday_out) {
    const i64 jan1 = trt_crt_days_from_civil(yy, 1, 1);
    *yday_out = (i32)(z - 719468 - jan1);
  }
  if (wday_out) {
    // 1970-01-01 was a Thursday (4). z here is still the shifted value.
    i64 days = z - 719468;
    i64 wd = (days + 4) % 7;
    if (wd < 0) wd += 7;
    *wday_out = (i32)wd;
  }
}

// Wine dlls/msvcrt/misc.c and math.c (42c95e676ec8). Mask both shift
// distances so a zero count never shifts by an entire word.
extern "C" u16 TRT_GUEST_ABI trt_crt_byteswap16(u16 value) { return __builtin_bswap16(value); }
extern "C" u32 TRT_GUEST_ABI trt_crt_byteswap32(u32 value) { return __builtin_bswap32(value); }
extern "C" u64 TRT_GUEST_ABI trt_crt_byteswap64(u64 value) { return __builtin_bswap64(value); }
extern "C" u32 TRT_GUEST_ABI trt_crt_rotl32(u32 value, i32 shift) {
  const u32 count = u32(shift);
  return (value << (count & 31u)) | (value >> ((0u - count) & 31u));
}
extern "C" u32 TRT_GUEST_ABI trt_crt_rotr32(u32 value, i32 shift) {
  const u32 count = u32(shift);
  return (value >> (count & 31u)) | (value << ((0u - count) & 31u));
}
extern "C" u64 TRT_GUEST_ABI trt_crt_rotl64(u64 value, i32 shift) {
  const u32 count = u32(shift);
  return (value << (count & 63u)) | (value >> ((0u - count) & 63u));
}
extern "C" u64 TRT_GUEST_ABI trt_crt_rotr64(u64 value, i32 shift) {
  const u32 count = u32(shift);
  return (value >> (count & 63u)) | (value << ((0u - count) & 63u));
}

// ---- scalar / errno / time -------------------------------------------------
extern "C" i32 trt_crt_errno_get(void) { return t_msvcrt_errno; }
extern "C" void trt_crt_errno_set(i32 err) { t_msvcrt_errno = err; }
extern "C" i32 trt_crt_timezone(void) { return g_msvcrt_timezone; }
extern "C" i32 trt_crt_sys_nerr(void) { return g_msvcrt_sys_nerr; }
// Wine dlls/msvcrt/misc.c (_encoded_null, 42c95e676ec8): it returns
// EncodePointer(NULL), NOT a "(null)" string.
extern "C" void* TRT_GUEST_ABI trt_crt_encoded_null(void) {
  return trt_EncodePointer(nullptr);
}
extern "C" i64 TRT_GUEST_ABI trt_crt_time64(i64* t) {
  i64 v = (i64)time(nullptr);
  if (t) *t = v;
  return v;
}
// NOTE: matches the existing crt_clock body ((i32)clock()). Host clock() ticks
// are CLOCKS_PER_SEC units, not MS milliseconds — that discrepancy predates
// this port and is left alone so both lanes agree; fix separately, not here.
extern "C" i32 TRT_GUEST_ABI trt_crt_clock(void) { return (i32)clock(); }
extern "C" const char* trt_crt_lconv_decimal_point(void) { return "."; }
extern "C" const char* trt_crt_lconv_empty(void) { return ""; }

// Wine dlls/msvcrt/errno.c MSVCRT__sys_errlist (42c95e676ec8), 44 entries.
// Index 0..43; g_msvcrt_sys_nerr == 43.
static const char* const k_trt_crt_sys_errlist[44] = {
  "Success",
  "Operation not permitted",             // 1  EPERM
  "No such file or directory",           // 2  ENOENT
  "No such process",                     // 3  ESRCH
  "Interrupted system call",             // 4  EINTR
  "Input/output error",                  // 5  EIO
  "No such device or address",           // 6  ENXIO
  "Argument list too long",              // 7  E2BIG
  "Exec format error",                   // 8  ENOEXEC
  "Bad file descriptor",                 // 9  EBADF
  "No child processes",                  // 10 ECHILD
  "Resource temporarily unavailable",    // 11 EAGAIN
  "Cannot allocate memory",              // 12 ENOMEM
  "Permission denied",                   // 13 EACCES
  "Bad address",                         // 14 EFAULT
  "Unknown error",                       // 15 (generic)
  "Device or resource busy",             // 16 EBUSY
  "File exists",                         // 17 EEXIST
  "Invalid cross-device link",           // 18 EXDEV
  "No such device",                      // 19 ENODEV
  "Not a directory",                     // 20 ENOTDIR
  "Is a directory",                      // 21 EISDIR
  "Invalid argument",                    // 22 EINVAL
  "Too many open files in system",       // 23 ENFILE
  "Too many open files",                 // 24 EMFILE
  "Inappropriate ioctl for device",      // 25 ENOTTY
  "Unknown error",                       // 26 (generic)
  "File too large",                      // 27 EFBIG
  "No space left on device",             // 28 ENOSPC
  "Illegal seek",                        // 29 ESPIPE
  "Read-only file system",               // 30 EROFS
  "Too many links",                      // 31 EMLINK
  "Broken pipe",                         // 32 EPIPE
  "Numerical argument out of domain",    // 33 EDOM
  "Numerical result out of range",       // 34 ERANGE
  "Unknown error",                       // 35 (generic)
  "Resource deadlock avoided",           // 36 EDEADLK
  "Unknown error",                       // 37 (generic)
  "File name too long",                  // 38 ENAMETOOLONG
  "No locks available",                  // 39 ENOLCK
  "Function not implemented",            // 40 ENOSYS
  "Directory not empty",                 // 41 ENOTEMPTY
  "Invalid or incomplete multibyte or wide character",  // 42 EILSEQ
  "Unknown error",                       // 43 (generic)
};
extern "C" char* TRT_GUEST_ABI trt_crt_strerror(i32 e) {
  if (e < 0 || e > 43) return const_cast<char*>("Unknown error");
  return const_cast<char*>(k_trt_crt_sys_errlist[e]);
}
extern "C" i32 TRT_GUEST_ABI trt_crt_chmod(const char* p, i32 mode) {
  if (!p) return -1;
#ifdef _WIN32
  return ::_chmod(p, mode);
#else
  return ::chmod(p, (mode_t)mode);
#endif
}
extern "C" i32 TRT_GUEST_ABI trt_crt_mkdir(const char* p) {
  if (!p) return -1;
#ifdef _WIN32
  return ::_mkdir(p);
#else
  return ::mkdir(p, 0777);
#endif
}

// ---- strings / ctype / math ------------------------------------------------
// Thin, exact delegates. The MS ctype functions take an int; the host
// <ctype.h> functions take the same int (values 0..255 or EOF). The _l/_w
// variants are not part of this port.
extern "C" i32 TRT_GUEST_ABI trt_crt_atoi(const char* s) { return s ? atoi(s) : 0; }
extern "C" double TRT_GUEST_ABI trt_crt_atof(const char* s) { return s ? atof(s) : 0.0; }
extern "C" i32 TRT_GUEST_ABI trt_crt_abs(i32 x) {
  return (x == INT_MIN) ? x : (x < 0 ? -x : x);
}
extern "C" i32 TRT_GUEST_ABI trt_crt_labs(i32 x) {
  return (x == INT_MIN) ? x : (x < 0 ? -x : x);
}
extern "C" double TRT_GUEST_ABI trt_crt_floor(double x) { return floor(x); }
extern "C" double TRT_GUEST_ABI trt_crt_ldexp(double x, i32 e) { return ldexp(x, e); }
// Wine dlls/msvcrt/math.c (_ftol, 42c95e676ec8): truncate toward zero via
// cvttsd2si. _mm_cvttsd_si32 returns INT_MIN for NaN/inf/out-of-range, which
// matches the x87 fistp indefinite value.
extern "C" i32 TRT_GUEST_ABI trt_crt_ftol_val(double x) {
#if defined(__x86_64__) || defined(_M_X64)
  return _mm_cvttsd_si32(_mm_set_sd(x));
#else
  return (i32)x;
#endif
}
extern "C" void TRT_GUEST_ABI trt_crt_srand(u32 s) { srand((unsigned)s); }
extern "C" i32 TRT_GUEST_ABI trt_crt_rand(void) { return (i32)rand(); }
extern "C" void* TRT_GUEST_ABI trt_crt_memchr(const void* s, i32 c, u64 n) {
  // memchr(const void*,...) returns const void* in C++; the guest wants void*.
  return s ? const_cast<void*>(memchr(s, c, (size_t)n)) : nullptr;
}
extern "C" i32 TRT_GUEST_ABI trt_crt_strncmp(const char* a, const char* b, u64 n) {
  if (!a || !b) return (a == b) ? 0 : (a ? 1 : -1);
  return strncmp(a, b, (size_t)n);
}
extern "C" i32 TRT_GUEST_ABI trt_crt_stricmp(const char* a, const char* b) {
  if (!a || !b) return (a == b) ? 0 : (a ? 1 : -1);
#ifdef _WIN32
  return _stricmp(a, b);
#else
  return strcasecmp(a, b);
#endif
}
extern "C" i32 TRT_GUEST_ABI trt_crt_strnicmp(const char* a, const char* b, u64 n) {
  if (!a || !b) return (a == b) ? 0 : (a ? 1 : -1);
#ifdef _WIN32
  return _strnicmp(a, b, (size_t)n);
#else
  return strncasecmp(a, b, (size_t)n);
#endif
}
extern "C" char* TRT_GUEST_ABI trt_crt_strrchr(const char* s, i32 c) {
  return s ? const_cast<char*>(strrchr(s, c)) : nullptr;
}
extern "C" char* TRT_GUEST_ABI trt_crt_strncat(char* d, const char* s, u64 n) {
  return (d && s) ? strncat(d, s, (size_t)n) : d;
}
extern "C" i64 TRT_GUEST_ABI trt_crt_strtol(const char* s, char** end, i32 base) {
  return s ? (i64)strtol(s, end, base) : 0;
}
extern "C" i64 TRT_GUEST_ABI trt_crt_strtoi64(const char* s, char** end, i32 base) {
  return s ? (i64)strtoll(s, end, base) : 0;
}
extern "C" u64 TRT_GUEST_ABI trt_crt_strtoui64(const char* s, char** end, i32 base) {
  return s ? (u64)strtoull(s, end, base) : 0;
}
extern "C" i32 TRT_GUEST_ABI trt_crt_isalpha(i32 c) { return isalpha(c) != 0; }
extern "C" i32 TRT_GUEST_ABI trt_crt_isdigit(i32 c) { return isdigit(c) != 0; }
extern "C" i32 TRT_GUEST_ABI trt_crt_isgraph(i32 c) { return isgraph(c) != 0; }
extern "C" i32 TRT_GUEST_ABI trt_crt_islower(i32 c) { return islower(c) != 0; }
extern "C" i32 TRT_GUEST_ABI trt_crt_isprint(i32 c) { return isprint(c) != 0; }
extern "C" i32 TRT_GUEST_ABI trt_crt_isspace(i32 c) { return isspace(c) != 0; }
extern "C" i32 TRT_GUEST_ABI trt_crt_isupper(i32 c) { return isupper(c) != 0; }
extern "C" i32 TRT_GUEST_ABI trt_crt_isxdigit(i32 c) { return isxdigit(c) != 0; }
extern "C" i32 TRT_GUEST_ABI trt_crt_tolower(i32 c) { return tolower(c); }
extern "C" i32 TRT_GUEST_ABI trt_crt_toupper(i32 c) { return toupper(c); }

// ---- file IO (host fd / FILE* level) ---------------------------------------
// These operate on HOST fds / FILE*s. The guest fd/slot mapping lives in the
// callers (bridge_msvcrt.cpp crt_* wrappers, x86 trap lane). No host pointer
// or Unix fd ever appears in guest memory. Flag translation follows Wine
// dlls/msvcrt/file.c (_open / _sopen_dispatch, 42c95e676ec8).
//
// MS _O_* flag values (same on every platform; <fcntl.h> on Linux does NOT
// define the _O_* names, so they are spelled out numerically here).
static const i32 kMsvcrt_O_RDONLY = 0x0000;
static const i32 kMsvcrt_O_WRONLY = 0x0001;
static const i32 kMsvcrt_O_RDWR = 0x0002;
static const i32 kMsvcrt_O_APPEND = 0x0008;
static const i32 kMsvcrt_O_CREAT = 0x0100;
static const i32 kMsvcrt_O_TRUNC = 0x0200;
static const i32 kMsvcrt_O_EXCL = 0x0400;
static const i32 kMsvcrt_O_TEMPORARY = 0x0040;  // advisory: not auto-deleted
static const i32 kMsvcrt_O_TEXT = 0x4000;
static const i32 kMsvcrt_O_BINARY = 0x8000;

extern "C" i32 trt_crt_valid_setmode(i32 mode) {
  return (mode == kMsvcrt_O_TEXT || mode == kMsvcrt_O_BINARY) ? 1 : 0;
}
extern "C" int trt_crt_open_vfs_fd(const char* path, i32 oflags, i32 pmode,
                                   i32* textmode_out, int* err_out) {
  if (!path || !path[0]) {
    if (err_out) *err_out = ENOENT;
    return -1;
  }
  const i32 access = oflags & 0x0003;
  if (access == 3) {
    if (err_out) *err_out = EINVAL;
    return -1;
  }
  i32 tmode = 0;
  if (oflags & kMsvcrt_O_BINARY) tmode = kMsvcrt_O_BINARY;
  else if (oflags & kMsvcrt_O_TEXT) tmode = kMsvcrt_O_TEXT;
  else tmode = g_msvcrt_fmode;
  if (textmode_out) *textmode_out = tmode;
#ifdef _WIN32
  // MSVC's _open takes the MS flags directly.
  const int fd = ::_open(path, oflags, pmode);
#else
  int hostflags = (access == 0) ? O_RDONLY : (access == 1) ? O_WRONLY : O_RDWR;
  if (oflags & kMsvcrt_O_APPEND) hostflags |= O_APPEND;
  if (oflags & kMsvcrt_O_CREAT) hostflags |= O_CREAT;
  if (oflags & kMsvcrt_O_TRUNC) hostflags |= O_TRUNC;
  if (oflags & kMsvcrt_O_EXCL) hostflags |= O_EXCL;
  // _O_TEMPORARY is advisory here: the file is created normally and is NOT
  // auto-deleted on close (the slot layer does not track it). Noted, not faked.
  mode_t mode = 0666;
  if (pmode != 0) {
    mode_t m = 0;
    if (pmode & 0x0100) m |= 0400;  // _S_IREAD
    if (pmode & 0x0080) m |= 0200;  // _S_IWRITE
    if (m != 0) mode = m;
  }
  const int fd = ::open(path, hostflags, mode);
#endif
  if (fd < 0 && err_out) *err_out = errno;
  return fd;
}
extern "C" FILE* trt_crt_open_vfs_stream(const char* path, const char* mode,
                                         int* host_fd_out, int* err_out) {
  // Reuse the bridge's own VFS open (retry + z-delete marking) — one path.
  return open_vfs_os_stream(path, nullptr, mode, host_fd_out, err_out);
}
extern "C" FILE* trt_crt_fdopen_host(int host_fd, const char* mode, int* err_out) {
  if (host_fd < 0 || !mode || !mode[0]) {
    if (err_out) *err_out = (host_fd < 0) ? EBADF : EINVAL;
    return nullptr;
  }
#ifdef _WIN32
  FILE* f = ::_fdopen(host_fd, mode);
#else
  FILE* f = ::fdopen(host_fd, mode);
#endif
  if (!f && err_out) *err_out = errno;
  return f;
}
extern "C" int trt_crt_close_host(FILE* stream, int host_fd, int* err_out) {
  // A stream owns its fd: fclose closes both, so host_fd is ignored when a
  // stream is given (closing it again would double-close a possibly reused fd).
  if (stream) {
    const int r = fclose(stream);
    if (r != 0 && err_out) *err_out = errno;
    return r;
  }
  if (host_fd >= 0) {
#ifdef _WIN32
    const int r = ::_close(host_fd);
#else
    const int r = ::close(host_fd);
#endif
    if (r != 0 && err_out) *err_out = errno;
    return r;
  }
  if (err_out) *err_out = EBADF;
  return -1;
}
extern "C" i32 trt_crt_read_host(int host_fd, void* buf, u32 cnt, int* err_out) {
  if (host_fd < 0 || !buf) {
    if (err_out) *err_out = (host_fd < 0) ? EBADF : EINVAL;
    return -1;
  }
  if (cnt == 0) return 0;
#ifdef _WIN32
  const int n = ::_read(host_fd, buf, cnt);
#else
  const ssize_t n = ::read(host_fd, buf, (size_t)cnt);
#endif
  if (n < 0 && err_out) *err_out = errno;
  return (i32)n;
}
extern "C" i32 trt_crt_write_host(int host_fd, const void* buf, u32 cnt, int* err_out) {
  if (host_fd < 0 || !buf) {
    if (err_out) *err_out = (host_fd < 0) ? EBADF : EINVAL;
    return -1;
  }
  if (cnt == 0) return 0;
#ifdef _WIN32
  const int n = ::_write(host_fd, buf, cnt);
#else
  const ssize_t n = ::write(host_fd, buf, (size_t)cnt);
#endif
  if (n < 0 && err_out) *err_out = errno;
  return (i32)n;
}
extern "C" i64 trt_crt_lseeki64_host(int host_fd, i64 off, i32 origin, int* err_out) {
  if (host_fd < 0) {
    if (err_out) *err_out = EBADF;
    return -1;
  }
#ifdef _WIN32
  const i64 r = ::_lseeki64(host_fd, off, origin);
#else
  const off_t r = ::lseek(host_fd, (off_t)off, origin);
#endif
  if (r < 0 && err_out) *err_out = errno;
  return (i64)r;
}
extern "C" i32 trt_crt_filelength_host(int host_fd, int* err_out) {
  if (host_fd < 0) {
    if (err_out) *err_out = EBADF;
    return -1;
  }
#ifdef _WIN32
  struct _stat64 st;
  if (::_fstat64(host_fd, &st) != 0) {
    if (err_out) *err_out = errno;
    return -1;
  }
#else
  struct stat st;
  if (::fstat(host_fd, &st) != 0) {
    if (err_out) *err_out = errno;
    return -1;
  }
#endif
  return (i32)st.st_size;
}
extern "C" i32 trt_crt_fstat64_host(int host_fd, trt_crt_stat64* out, int* err_out) {
  if (host_fd < 0 || !out) {
    if (err_out) *err_out = (host_fd < 0) ? EBADF : EINVAL;
    return -1;
  }
#ifdef _WIN32
  struct _stat64 st;
  if (::_fstat64(host_fd, &st) != 0) {
    if (err_out) *err_out = errno;
    return -1;
  }
#else
  struct stat st;
  if (::fstat(host_fd, &st) != 0) {
    if (err_out) *err_out = errno;
    return -1;
  }
#endif
  memset(out, 0, sizeof(*out));
  out->st_dev = (u32)st.st_dev;
  out->st_ino = (u16)st.st_ino;
  out->st_mode = (u16)st.st_mode;
  out->st_nlink = (i16)st.st_nlink;
  out->st_uid = (i16)st.st_uid;
  out->st_gid = (i16)st.st_gid;
  out->st_rdev = (u32)st.st_rdev;
  out->st_size = (i64)st.st_size;
  out->w_atime = (i64)st.st_atime;
  out->w_mtime = (i64)st.st_mtime;
  out->w_ctime = (i64)st.st_ctime;
  return 0;
}
extern "C" i64 trt_crt_osfhandle_host(int host_fd) {
  if (host_fd < 0) return -1;
#ifdef _WIN32
  return (i64)::_get_osfhandle(host_fd);
#else
  return (i64)host_fd;
#endif
}

// ---- time conversion -------------------------------------------------------
// Civil math (above), no host tzfile/localtime_r dependency. _localtime64
// applies the bridge's _timezone (seconds local is BEHIND UTC); the bridge
// has no DST data (crt__tzset is a no-op), so tm_isdst is 0.
extern "C" i32 trt_crt_gmtime64_fill(const i64* secs, trt_crt_tm* out) {
  if (!secs || !out) return -1;
  const i64 days = trt_crt_floor_div(*secs, 86400);
  const i64 rem = *secs - days * 86400;  // [0, 86399]
  i32 y = 0;
  u32 m = 0, d = 0;
  i32 yday = 0, wday = 0;
  trt_crt_civil_from_days(days, &y, &m, &d, &yday, &wday);
  out->tm_sec = (i32)(rem % 60);
  out->tm_min = (i32)((rem / 60) % 60);
  out->tm_hour = (i32)(rem / 3600);
  out->tm_mday = (i32)d;
  out->tm_mon = (i32)m - 1;
  out->tm_year = y - 1900;
  out->tm_wday = wday;
  out->tm_yday = yday;
  out->tm_isdst = 0;
  return 0;
}
extern "C" i32 trt_crt_localtime64_fill(const i64* secs, trt_crt_tm* out, int* err_out) {
  if (!secs || !out) {
    if (err_out) *err_out = EINVAL;
    return -1;
  }
  const i64 local = *secs - (i64)g_msvcrt_timezone;
  return trt_crt_gmtime64_fill(&local, out);
}

// ---- printf formatting -----------------------------------------------------
// Ported from the proven format_ms_va_ptr in git history (HEAD
// src/trt/bridge_msvcrt.cpp), with its u64-array reader replaced by the
// trt_crt_va_reader interface. Same behavior: width/prec/*, I64/ll/l/h/z,
// %s/%S/%c/%C/%f/%e/%g/%p/%d/%i/%u/%x/%X/%o, %% and unknown-conversion passthrough.
static i32 crt_format_va(char* out, size_t cap, const char* fmt, bool terminate,
                         const trt_crt_va_reader* rd, bool secure) {
  if (!rd || !fmt) return -1;
  size_t pos = 0;
  auto next_arg = [&](bool wide = false) -> u64 { return rd->next_u32_or_u64(rd->user, wide); };
  auto putc_out = [&](char c) {
    if (out && pos < cap && (!terminate || pos + 1 < cap)) out[pos] = c;
    ++pos;
  };
  const size_t limit = (!terminate || !cap) ? cap : cap - 1;
  auto puts_out = [&](const char* text, size_t count) {
    if (out && pos < limit) memcpy(out + pos, text, std::min(count, limit - pos));
    pos += count;
  };
  auto pad_out = [&](int count, char value) {
    if (count <= 0) return;
    if (out && pos < limit) memset(out + pos, value, std::min((size_t)count, limit - pos));
    pos += (size_t)count;
  };
  auto format_number = [&](const char* spec, auto value) -> bool {
    char scratch[128];
    const int n = snprintf(scratch, sizeof(scratch), spec, value);
    if (n < 0) return false;
    const size_t needed = (size_t)n;
    const size_t copy = out && pos < limit ? std::min(needed, limit - pos) : 0;
    if (copy >= sizeof(scratch)) {
      std::unique_ptr<char[]> buffer(new (std::nothrow) char[copy + 1]);
      if (!buffer || snprintf(buffer.get(), copy + 1, spec, value) != n) return false;
      puts_out(buffer.get(), needed);
    } else {
      puts_out(scratch, needed);
    }
    return true;
  };
  for (const char* p = fmt; p && *p; ++p) {
    if (*p != '%') { putc_out(*p); continue; }
    ++p;
    if (*p == '%') { putc_out('%'); continue; }
    char spec[32];
    size_t si = 0;
    spec[si++] = '%';
    bool zero = false, left = false;
    while ((*p == '-' || *p == '+' || *p == ' ' || *p == '#' || *p == '0') &&
           si + 1 < sizeof(spec)) {
      if (*p == '0') zero = true;
      if (*p == '-') left = true;
      spec[si++] = *p++;
    }
    int width = -1, prec = -1;
    if (*p == '*') {
      width = (int)(i32)next_arg();
      ++p;
      if (si + 12 < sizeof(spec)) si += (size_t)snprintf(spec + si, sizeof(spec) - si, "%d", width);
    } else {
      while (isdigit((u8)*p) && si + 1 < sizeof(spec)) {
        if (width < 0) width = 0;
        if (width > (INT_MAX - (*p - '0')) / 10) return -1;
        width = width * 10 + (*p - '0');
        spec[si++] = *p++;
      }
    }
    if (*p == '.') {
      if (si + 1 < sizeof(spec)) spec[si++] = '.';
      ++p;
      if (*p == '*') {
        prec = (int)(i32)next_arg();
        ++p;
        if (si + 12 < sizeof(spec)) si += (size_t)snprintf(spec + si, sizeof(spec) - si, "%d", prec);
      } else {
        prec = 0;
        while (isdigit((u8)*p) && si + 1 < sizeof(spec)) {
          if (prec > (INT_MAX - (*p - '0')) / 10) return -1;
          prec = prec * 10 + (*p - '0');
          spec[si++] = *p++;
        }
      }
    }
    int len_mod = 0;
    if (p[0] == 'I' && p[1] == '6' && p[2] == '4') { len_mod = 2; p += 3; }
    else if (p[0] == 'I' && p[1] == '3' && p[2] == '2') { len_mod = 0; p += 3; }
    else if (p[0] == 'l' && p[1] == 'l') { len_mod = 2; p += 2; }
    else if (*p == 'l') { len_mod = 1; ++p; }
    else if (*p == 'h') { ++p; if (*p == 'h') ++p; }
    else if (*p == 'j') { len_mod = 2; ++p; }
    else if (*p == 'z' || *p == 't' || *p == 'I') { len_mod = 3; ++p; }
    char conv = *p;
    if (secure && !strchr("sScCdiuxXopfFeEgG", conv)) return -1;
    if (!conv) {
      if (secure) return -1;
      break;
    }

    if (conv == 's' || conv == 'S') {
      u64 ptrv = next_arg(rd->ptr_64);
      const bool wide = (conv == 'S' || len_mod == 1);
      if (wide) {
        const u16* ws = rd->map_wstr(rd->user, ptrv);
        char tmp[512];
        if (!ws) snprintf(tmp, sizeof(tmp), "(null)");
        else u16_to_ascii(ws, tmp, sizeof(tmp));
        size_t l = strlen(tmp);
        if (prec >= 0 && (size_t)prec < l) l = (size_t)prec;
        if (!left && width > 0 && (size_t)width > l) pad_out(width - (int)l, zero ? '0' : ' ');
        puts_out(tmp, l);
        if (left && width > 0 && (size_t)width > l) pad_out(width - (int)l, ' ');
      } else {
        const char* s = rd->map_cstr(rd->user, ptrv);
        if (!s) s = "(null)";
        size_t l = strlen(s);
        if (prec >= 0 && (size_t)prec < l) l = (size_t)prec;
        if (!left && width > 0 && (size_t)width > l) pad_out(width - (int)l, zero ? '0' : ' ');
        puts_out(s, l);
        if (left && width > 0 && (size_t)width > l) pad_out(width - (int)l, ' ');
      }
      continue;
    }
    if (conv == 'c' || conv == 'C') {
      putc_out((char)(u8)next_arg());
      continue;
    }
    if (conv == 'f' || conv == 'F' || conv == 'e' || conv == 'E' ||
        conv == 'g' || conv == 'G') {
      u64 bits = rd->next_f64_bits(rd->user);
      double d = 0.0;
      memcpy(&d, &bits, 8);
      if (si + 1 >= sizeof(spec)) return -1;
      spec[si] = conv; spec[si + 1] = 0;
      if (!format_number(spec, d)) return -1;
    } else if (conv == 'p') {
      void* vp = (void*)(uintptr_t)next_arg(rd->ptr_64);
      if (!format_number("%p", vp)) return -1;
    } else if (conv == 'd' || conv == 'i') {
      u64 raw = next_arg(len_mod == 2 || (len_mod == 3 && rd->ptr_64));
      i64 v = (len_mod == 2 || (len_mod == 3 && rd->ptr_64)) ? (i64)raw : (i64)(i32)raw;
      if (si + 3 >= sizeof(spec)) return -1;
      spec[si++] = 'l'; spec[si++] = 'l'; spec[si++] = conv; spec[si] = 0;
      if (!format_number(spec, (long long)v)) return -1;
    } else if (conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o') {
      u64 raw = next_arg(len_mod == 2 || (len_mod == 3 && rd->ptr_64));
      u64 v = (len_mod == 2 || (len_mod == 3 && rd->ptr_64)) ? raw : (u64)(u32)raw;
      if (si + 3 >= sizeof(spec)) return -1;
      spec[si++] = 'l'; spec[si++] = 'l'; spec[si++] = conv; spec[si] = 0;
      if (!format_number(spec, (unsigned long long)v)) return -1;
    } else {
      putc_out(conv);
    }
  }
  if (out && pos < cap) out[pos] = 0;
  else if (out && cap && terminate) out[cap - 1] = 0;
  return pos <= INT_MAX ? (int)pos : -1;
}

extern "C" i32 trt_crt_format_va(char* out, size_t cap, const char* fmt, bool terminate,
                                 const trt_crt_va_reader* rd) {
  return crt_format_va(out, cap, fmt, terminate, rd, false);
}

// Wine dlls/msvcrt/wcs.c, vsnprintf_s_l_opt (42c95e676ec8).
extern "C" i32 trt_crt_format_secure(char* out, size_t size, size_t count, const char* fmt,
                                     const trt_crt_va_reader* rd, i32* error) {
  if (!fmt || (!out && (size || count)) || (out && !size)) {
    if (out && size) out[0] = 0;
    *error = EINVAL;
    return -1;
  }
  if (!out) return 0;
  const bool truncate = count == SIZE_MAX;
  const size_t limit = truncate ? size : std::min(size, count + 1);
  const i32 written = crt_format_va(out, limit, fmt, true, rd, true);
  if (written < 0) {
    out[0] = 0;
    *error = EINVAL;
    return -1;
  }
  if (static_cast<size_t>(written) < limit) return written;
  if (!truncate && count >= size) {
    memset(out, 0, size);
    *error = ERANGE;
  }
  return -1;
}

// Wine dlls/msvcrt/string.c, strcpy_s and strncpy_s (42c95e676ec8).
extern "C" i32 trt_crt_copy_secure(char* out, size_t size, const char* source,
                                   size_t count, bool truncate) {
  if (!out || !size) return EINVAL;
  if (!source) {
    out[0] = 0;
    return EINVAL;
  }
  const size_t limit = std::min(size, count);
  size_t offset = 0;
  while (offset < limit && source[offset]) {
    out[offset] = source[offset];
    ++offset;
  }
  if (offset < size) {
    out[offset] = 0;
    return 0;
  }
  if (truncate) {
    out[size - 1] = 0;
    return 80;  // STRUNCATE
  }
  out[0] = 0;
  return ERANGE;
}

// ---- scanf ---------------------------------------------------------------
// Ported from the proven sscanf_impl in git history (HEAD
// src/trt/bridge_msvcrt.cpp lines 2475-2608), with its ms_va_list reads
// replaced by the trt_crt_scan_reader interface. Same behavior, including
// %n, %c/%s widths, secure-size caps, and the EOF/assigned return rules.
// The reader's next_out_ptr consumes the output pointer (and, when need_cap,
// the following size vararg) — the same order the original read them in.
extern "C" i32 trt_crt_sscanf_va(const char* str, const char* fmt, bool secure_sizes,
                                const trt_crt_scan_reader* rd) {
  if (!str || !fmt || !rd) return -1;
  const char* s = str;
  const char* f = fmt;
  int assigned = 0;
  while (*f) {
    if (isspace((u8)*f)) {
      while (isspace((u8)*f)) ++f;
      while (isspace((u8)*s)) ++s;
      continue;
    }
    if (*f != '%') {
      if (*s != *f) return assigned;
      ++s; ++f;
      continue;
    }
    ++f;
    if (*f == '%') {
      if (*s != '%') return assigned;
      ++s; ++f;
      continue;
    }
    bool suppress = false;
    if (*f == '*') { suppress = true; ++f; }
    int width = 0;
    while (isdigit((u8)*f)) { width = width * 10 + (*f - '0'); ++f; }
    int len_mod = 0;
    if (f[0] == 'l' && f[1] == 'l') { len_mod = 2; f += 2; }
    else if (f[0] == 'I' && f[1] == '6' && f[2] == '4') { len_mod = 2; f += 3; }
    else if (*f == 'l') { len_mod = 1; ++f; }
    else if (*f == 'h') { len_mod = 4; ++f; if (*f == 'h') { len_mod = 5; ++f; } }
    else if (*f == 'z') { len_mod = 2; ++f; }
    const char conv = *f++;
    if (!conv) break;
    if (conv == 'n') {
      if (!suppress) {
        void* p = rd->next_out_ptr(rd->user, sizeof(int), nullptr, false);
        if (!p) return assigned;
        if (p) *(int*)p = (int)(s - str);
      }
      continue;
    }
    if (conv == 'c') {
      const int cnt = width ? width : 1;
      u64 cap = (u64)cnt;
      char* dst = nullptr;
      if (!suppress) dst = (char*)rd->next_out_ptr(rd->user, 1, &cap, secure_sizes);
      if (!suppress && (!dst || (u64)cnt>cap)) return assigned;
      for (int i = 0; i < cnt; ++i) {
        if (!*s) return assigned ? assigned : -1;
        if (dst && (u64)i < cap) dst[i] = *s;
        ++s;
      }
      if (!suppress) ++assigned;
      continue;
    }
    while (isspace((u8)*s)) ++s;
    if (!*s) return assigned ? assigned : -1;
    if (conv == 's') {
      u64 cap = 65536u;
      char* dst = nullptr;
      if (!suppress) dst = (char*)rd->next_out_ptr(rd->user, 1, &cap, secure_sizes);
      if (cap == 0 || (!suppress && !dst)) return assigned;
      u64 n = 0;
      while (*s && !isspace((u8)*s) && (!width || (int)n < width)) {
        if (dst && n + 1 < cap) dst[n] = *s;
        ++n; ++s;
      }
      if (n == 0) return assigned;
      if (secure_sizes && dst && n>=cap) { dst[0]=0; return assigned; }
      if (dst) dst[n < cap ? n : cap - 1] = 0;
      if (!suppress) ++assigned;
    } else if (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o') {
      char tmp[128];
      int n = 0;
      const char* start = s;
      if ((conv == 'd' || conv == 'i') && (*s == '-' || *s == '+') && (!width || n < width)) {
        tmp[n++] = *s++;
      }
      while (*s && n < 126 && (!width || n < width)) {
        bool ok = false;
        if (conv == 'x' || conv == 'X') ok = isxdigit((u8)*s) || ((n <= 2) && (*s == 'x' || *s == 'X'));
        else if (conv == 'o') ok = (*s >= '0' && *s <= '7');
        else if (conv == 'i') ok = isxdigit((u8)*s) || *s == 'x' || *s == 'X';
        else ok = isdigit((u8)*s) != 0;
        if (!ok) break;
        tmp[n++] = *s++;
      }
      tmp[n] = 0;
      char* endp = nullptr;
      const int base = (conv == 'x' || conv == 'X') ? 16 : (conv == 'o' ? 8 : (conv == 'i' ? 0 : 10));
      if (conv == 'd' || conv == 'i') {
        long long v = strtoll(tmp, &endp, base);
        if (!endp || endp == tmp) { s = start; return assigned; }
        s = start + (endp - tmp);
        if (!suppress) {
          const size_t sz = (len_mod == 2) ? 8 : (len_mod == 4) ? 2 : (len_mod == 5) ? 1 : 4;
          void* p = rd->next_out_ptr(rd->user, sz, nullptr, false);
          if (!p) return assigned;
          if (len_mod == 2) *(i64*)p = (i64)v;
          else if (len_mod == 4) *(i16*)p = (i16)v;
          else if (len_mod == 5) *(signed char*)p = (signed char)v;
          else *(i32*)p = (i32)v;
          ++assigned;
        }
      } else {
        unsigned long long v = strtoull(tmp, &endp, base);
        if (!endp || endp == tmp) { s = start; return assigned; }
        s = start + (endp - tmp);
        if (!suppress) {
          const size_t sz = (len_mod == 2) ? 8 : (len_mod == 4) ? 2 : (len_mod == 5) ? 1 : 4;
          void* p = rd->next_out_ptr(rd->user, sz, nullptr, false);
          if (!p) return assigned;
          if (len_mod == 2) *(u64*)p = (u64)v;
          else if (len_mod == 4) *(u16*)p = (u16)v;
          else if (len_mod == 5) *(u8*)p = (u8)v;
          else *(u32*)p = (u32)v;
          ++assigned;
        }
      }
    } else if (conv == 'f' || conv == 'F' || conv == 'e' || conv == 'E' || conv == 'g' || conv == 'G') {
      char tmp[128];
      int n = 0;
      const char* start = s;
      while (*s && !isspace((u8)*s) && n < 126 && (!width || n < width)) tmp[n++] = *s++;
      tmp[n] = 0;
      char* endp = nullptr;
      double d = strtod(tmp, &endp);
      if (!endp || endp == tmp) { s = start; return assigned; }
      s = start + (endp - tmp);
      if (!suppress) {
        const size_t sz = (len_mod == 1) ? 8 : 4;
        void* p = rd->next_out_ptr(rd->user, sz, nullptr, false);
        if (!p) return assigned;
        if (len_mod == 1) *(double*)p = d;
        else *(float*)p = (float)d;
        ++assigned;
      }
    } else {
      return assigned;
    }
  }
  return assigned;
}

// ---- exception filters -----------------------------------------------------
// Wine dlls/msvcrt/except.c (__CppXcptFilter, 42c95e676ec8): only C++
// exceptions (0xE06D7363) are filtered; anything else continues the search.
// _XcptFilter executes the handler for a C++ exception, so return
// EXCEPTION_EXECUTE_HANDLER (1) for one, EXCEPTION_CONTINUE_SEARCH (0) else.
extern "C" i32 TRT_GUEST_ABI trt_crt_CppXcptFilter(u32 ex, void* ptrs) {
  (void)ptrs;
  return (ex == 0xE06D7363u) ? 1 : 0;
}
// NOTE: trt_crt_C_specific_handler is NOT defined here. It delegates to the
// bridge's static crt___C_specific_handler, which is defined later in
// bridge_msvcrt.cpp — so the wrapper lives right after that definition in
// bridge_msvcrt.cpp (a forward declaration here created a duplicate-declaration
// overload). See the splice script.
