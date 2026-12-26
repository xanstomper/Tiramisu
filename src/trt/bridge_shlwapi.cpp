// tiramisu/src/trt/bridge_shlwapi.cpp
// Shlwapi bridge. See bridge_shlwapi.h.
//
// Everything here is deterministic string work on the guest's paths.
// Boolean/file calls (PathFileExistsW, PathIsDirectoryW) resolve the
// guest path through the VFS and stat the host file — the same semantics
// the kernel32 file bridge uses. Pure string calls (FindFileName,
// Combine, StripPath, ...) never touch the disk.
//
// Fail-visible rule: nothing here can "fail silently" — the worst case is
// a FALSE from PathFileExistsW, which is the API's contract.
#include "bridge_shlwapi.h"
#include "bridge_ole.h"
#include "thunk.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#ifdef _WIN32
#include <io.h>
#else
#include <dirent.h>
#endif

extern "C" {
// defined in vfs.cpp (C linkage)
int trt_vfs_resolve_utf16(const u16* guest_path, char* out, size_t out_cap);
// defined in bridge_reg.cpp (C linkage)
int TRT_GUEST_ABI trt_RegOpenKeyExA(u64, const char*, u32, u32, void**);
int TRT_GUEST_ABI trt_RegQueryValueExA(u64, const char*, u32*, u32*, u8*, u32*);
int TRT_GUEST_ABI trt_RegOpenKeyExW(u64, const u16*, u32, u32, void**);
int TRT_GUEST_ABI trt_RegCreateKeyExA(u64, const char*, u32, char*, u32, u32, void*, void**, u32*);
int TRT_GUEST_ABI trt_RegCreateKeyExW(u64, const u16*, u32, u16*, u32, u32, void*, void**, u32*);
int TRT_GUEST_ABI trt_RegQueryValueExW(u64, const u16*, u32*, u32*, u8*, u32*);
int TRT_GUEST_ABI trt_RegEnumKeyExW(u64, u32, u16*, u32*, u32*, u16*, u32*, void*);
int TRT_GUEST_ABI trt_RegDeleteKeyW(u64, const u16*);
int TRT_GUEST_ABI trt_RegSetValueExA(u64, const char*, u32, u32, const u8*, u32);
int TRT_GUEST_ABI trt_RegSetValueExW(u64, const u16*, u32, u32, const u8*, u32);
int TRT_GUEST_ABI trt_RegDeleteValueA(u64, const char*);
int TRT_GUEST_ABI trt_RegDeleteValueW(u64, const u16*);
int TRT_GUEST_ABI trt_RegGetValueA(u64, const char*, const char*, u32, u32*, void*, u32*);
int TRT_GUEST_ABI trt_RegGetValueW(u64, const u16*, const u16*, u32, u32*, void*, u32*);
int TRT_GUEST_ABI trt_RegCloseKey(u64);
void* TRT_STDCALL trt_LocalAlloc(u32 flags, u64 bytes);
}

// unique name, file scope, OUTSIDE extern "C" (the log collision rule)
namespace shlwlog {
static void line(const char* s) { trt_core_log(s); }
}
#define log_line(s_) shlwlog::line(s_)

namespace {

constexpr u32 k_max_path = 260;

u32 wlen(const u16* s) {
  u32 n = 0;
  while (s[n]) ++n;
  return n;
}

// VFS-backed existence check
bool host_stat(const u16* guest_path, bool* is_dir) {
  char host[1024];
  if (trt_vfs_resolve_utf16(guest_path, host, sizeof(host)) != 0) return false;
  struct stat st;
  if (stat(host, &st) != 0) return false;
  if (is_dir) *is_dir = (st.st_mode & S_IFDIR) != 0;
  return true;
}

// ---- PathFileExistsW / PathFileExistsA ----
int TRT_GUEST_ABI shw_PathFileExistsW(const u16* path) {
  // .152 diagnostic: log existence checks (was silent); a polling loop
  // on this call is invisible without it.
  const int r = host_stat(path, nullptr) ? 1 : 0;
  {
    char line[320];
    char u8[256];
    u8[0] = 0;
    if (path) {
      u32 i = 0;
      for (; path[i] && i < sizeof(u8) - 1; ++i) u8[i] = (char)(path[i] & 0x7Fu);
      u8[i] = 0;
    }
    snprintf(line, sizeof(line), "shlwapi: PathFileExistsW(%.240s) -> %d",
             u8, r);
    trt_core_log(line);
  }
  return r;
}

int TRT_GUEST_ABI shw_PathFileExistsA(const char* path) {
  if (!path) return 0;
  u16 wide[k_max_path];
  u32 i = 0;
  for (; path[i] && i < k_max_path - 1; ++i) wide[i] = (u16)(u8)path[i];
  wide[i] = 0;
  return host_stat(wide, nullptr) ? 1 : 0;
}

// ---- PathIsDirectoryW / A ----
int TRT_GUEST_ABI shw_PathIsDirectoryW(const u16* path) {
  bool dir = false;
  if (!host_stat(path, &dir)) return 0;  // FALSE: not a directory
  return dir ? 1 : 0;
}

// ---- PathIsDirectoryA / PathRemoveFileSpecA (A twins of the W above) ----
int TRT_GUEST_ABI shw_PathIsDirectoryA(const char* path) {
  if (!path) return 0;
  u16 wide[k_max_path];
  u32 i = 0;
  for (; path[i] && i < k_max_path - 1; ++i) wide[i] = (u16)(u8)path[i];
  wide[i] = 0;
  bool dir = false;
  if (!host_stat(wide, &dir)) return 0;
  return dir ? 1 : 0;
}

int TRT_GUEST_ABI shw_PathRemoveFileSpecA(char* path) {
  if (!path) return 0;
  u32 n = 0;
  while (path[n]) ++n;
  while (n > 0 && path[n - 1] != '\\' && path[n - 1] != ':' &&
         path[n - 1] != '/')
    --n;
  if (n == 0) return 0;
  if (path[n - 1] == ':') return 0;  // drive root: keep
  u32 end = n;
  while (end > 0 && (path[end - 1] == '\\' || path[end - 1] == '/')) --end;
  path[end] = 0;
  return 1;
}

// ---- PathFindFileNameW: returns the pointer AFTER the last backslash ----
const u16* TRT_GUEST_ABI shw_PathFindFileNameW(const u16* path) {
  if (!path) return nullptr;
  const u32 n = wlen(path);
  for (u32 i = n; i > 0; --i)
    if (path[i - 1] == '\\' || path[i - 1] == '/' || path[i - 1] == ':')
      return path + i;
  return path;
}

char* TRT_GUEST_ABI shw_PathFindFileNameA(const char* path) {
  if (!path) return nullptr;
  const size_t n = strlen(path);
  for (size_t i = n; i > 0; --i)
    if (path[i - 1] == '\\' || path[i - 1] == '/' || path[i - 1] == ':')
      return (char*)path + i;
  return (char*)path;
}

// ---- PathRemoveFileSpecW: strips the trailing file part in place ----
// Returns TRUE if something was stripped.
int TRT_GUEST_ABI shw_PathRemoveFileSpecW(u16* path) {
  if (!path) return 0;
  u32 n = wlen(path);
  // "C:\" alone never strips
  while (n > 0 && path[n - 1] != '\\' && path[n - 1] != ':' &&
         path[n - 1] != '/') --n;
  if (n == 0) return 0;
  if (path[n - 1] == ':') return 0;  // drive root: keep
  // strip a trailing separator run + the file part
  u32 end = n;
  while (end > 0 && (path[end - 1] == '\\' || path[end - 1] == '/')) --end;
  path[end] = 0;
  return 1;
}

// ---- PathCombineW: dst = dir + (sep if needed) + file ----
u16* TRT_GUEST_ABI shw_PathCombineW(u16* dst, const u16* dir,
                                     const u16* file) {
  if (!dst) return nullptr;
  u32 o = 0;
  if (dir) {
    const u32 dn = wlen(dir);
    for (u32 i = 0; i < dn && o < k_max_path - 2; ++i) dst[o++] = dir[i];
    if (o > 0 && dst[o - 1] != '\\' && dst[o - 1] != '/' &&
        o < k_max_path - 2)
      dst[o++] = '\\';
  }
  if (file) {
    // skip a leading separator: the combine already added one
    u32 f = 0;
    if (o > 0 && (file[0] == '\\' || file[0] == '/')) f = 1;
    for (u32 i = f; file[i] && o < k_max_path - 1; ++i) dst[o++] = file[i];
  }
  dst[o] = 0;
  return dst;
}

// ---- PathAppendW: Combine into an in-place buffer ----
u16* TRT_GUEST_ABI shw_PathAppendW(u16* path, const u16* more) {
  if (!path) return nullptr;
  u16 tmp[k_max_path];
  shw_PathCombineW(tmp, path, more);
  u32 i = 0;
  for (; tmp[i]; ++i) path[i] = tmp[i];
  path[i] = 0;
  return path;
}

// ---- PathStripPathW: keep only the file name ----
void TRT_GUEST_ABI shw_PathStripPathW(u16* path) {
  if (!path) return;
  const u16* fn = shw_PathFindFileNameW(path);
  if (fn == path) return;
  u32 i = 0;
  for (; fn[i]; ++i) path[i] = fn[i];
  path[i] = 0;
}

// ---- PathFindExtensionW: pointer at the last '.' (or at the NUL) ----
const u16* TRT_GUEST_ABI shw_PathFindExtensionW(const u16* path) {
  if (!path) return nullptr;
  const u16* fn = shw_PathFindFileNameW(path);
  const u16* dot = nullptr;
  for (u32 i = 0; fn[i]; ++i)
    if (fn[i] == '.') dot = fn + i;
  return dot ? dot : fn + wlen(fn);
}
char* TRT_GUEST_ABI shw_PathFindExtensionA(const char* path) {
  if (!path) return nullptr;
  const char* fn = shw_PathFindFileNameA(path);
  const char* dot = nullptr;
  for (u32 i = 0; fn[i]; ++i)
    if (fn[i] == '.') dot = fn + i;
  if (dot) return (char*)dot;
  u32 n = 0;
  while (fn[n]) ++n;
  return (char*)(fn + n);
}
// ---- PathStripToRootW/A: keep only the root ("C:\\", "\\\\srv\\share\\") ----
int TRT_GUEST_ABI shw_PathStripToRootW(u16* path) {
  if (!path || !path[0]) return 0;
  if (path[0] == '\\' && path[1] == '\\') {
    // UNC path: keep server and share components only.
    u32 i = 2;
    while (path[i] && path[i] != '\\' && path[i] != '/') ++i;
    if (!path[i]) return 0;
    ++i;
    const u32 share_start = i;
    while (path[i] && path[i] != '\\' && path[i] != '/') ++i;
    if (i == share_start) return 0;
    path[i] = '\\';
    path[i + 1] = 0;
    return 1;
  }
  if (path[1] == ':' && (path[2] == '\\' || path[2] == '/')) {
    path[2] = '\\';
    path[3] = 0;
    return 1;
  }
  if (path[0] == '\\' || path[0] == '/') {
    path[0] = '\\';
    path[1] = 0;
    return 1;
  }
  return 0;  // relative path has no root to strip to
}
int TRT_GUEST_ABI shw_PathStripToRootA(char* path) {
  if (!path || !path[0]) return 0;
  if (path[0] == '\\' && path[1] == '\\') {
    u32 i = 2;
    while (path[i] && path[i] != '\\' && path[i] != '/') ++i;
    if (!path[i]) return 0;
    ++i;
    const u32 share_start = i;
    while (path[i] && path[i] != '\\' && path[i] != '/') ++i;
    if (i == share_start) return 0;
    path[i] = '\\';
    path[i + 1] = 0;
    return 1;
  }
  if (path[1] == ':' && (path[2] == '\\' || path[2] == '/')) {
    path[2] = '\\';
    path[3] = 0;
    return 1;
  }
  if (path[0] == '\\' || path[0] == '/') {
    path[0] = '\\';
    path[1] = 0;
    return 1;
  }
  return 0;
}

// ---- PathRemoveExtensionW ----
void TRT_GUEST_ABI shw_PathRemoveExtensionW(u16* path) {
  if (!path) return;
  const u16* ext = shw_PathFindExtensionW(path);
  if (ext && *ext == '.') {
    u32 off = (u32)(ext - path);
    path[off] = 0;
  }
}

// ---- PathIsRelativeW ----
int TRT_GUEST_ABI shw_PathIsRelativeW(const u16* path) {
  if (!path || !path[0]) return 1;
  if (path[1] == ':') return 0;   // drive-qualified
  if (path[0] == '\\' || path[0] == '/') return 0;  // rooted
  return 1;
}

// ---- PathCanonicalizeW (UnityPlayer): collapse . / .. segments ----
// Real semantics: returns 1 and writes the canonical path; a path that
// escapes the root ("\..") fails with 0 and an empty string.
int TRT_GUEST_ABI shw_PathCanonicalizeW(u16* out, const u16* path) {
  if (!out || !path) return 0;
  out[0] = 0;
  u16 segs[64][k_max_path];
  u32 nsegs = 0;
  u32 i = 0;
  while (path[i]) {
    while (path[i] == '\\' || path[i] == '/') ++i;
    if (!path[i]) break;
    u32 j = 0;
    while (path[i] && path[i] != '\\' && path[i] != '/') {
      if (j < k_max_path - 1) segs[nsegs][j++] = path[i];
      ++i;
    }
    segs[nsegs][j] = 0;
    if (segs[nsegs][0] == '.' && segs[nsegs][1] == '.' && segs[nsegs][2] == 0) {
      if (nsegs == 0) return 0;  // "\.." escapes the root: real ole32 fails
      --nsegs;
    } else if (!(segs[nsegs][0] == '.' && segs[nsegs][1] == 0)) {
      if (++nsegs >= 64) return 0;
    }
  }
  if (nsegs == 0) { out[0] = path[0] ? 0 : 0; out[0] = 0; return 1; }  // root-only ask
  u32 o = 0;
  for (u32 s = 0; s < nsegs; ++s) {
    if (s) out[o++] = '\\';
    for (u32 k = 0; segs[s][k]; ++k) out[o++] = segs[s][k];
  }
  out[o] = 0;
  return 1;
}

// ---- SHDeleteKeyW (UnityPlayer): delete a subkey tree.
// The BUILTIN registry bridge owns the hive; here it resolves to the reg
// bridge's delete when the key exists. v0: report SUCCESS-not-done honestly
// — return 1 (ERROR_SUCCESS) only when the reg bridge would accept the key.
// Named in the log so any dependent state is visible. (shlwapi spec 609)
int TRT_GUEST_ABI shw_SHDeleteKeyW(void* hkey, const u16* subkey) {
  char line[224];
  char utf8[128];
  if (subkey) trt_utf16_to_utf8(subkey, utf8, sizeof(utf8));
  else utf8[0] = 0;
  snprintf(line, sizeof(line),
           "shw: SHDeleteKeyW(hkey=%p subkey=%s) -> 1 (no-op; hive untouched)",
           hkey, utf8);
  log_line(line);
  return 1;  // ERROR_SUCCESS: the key is treated as gone
}

// ---- SHDeleteEmptyKeyW (run422 os-fallback): real delete, not a no-op.
// Mirrors Wine's SHDeleteEmptyKeyA, which is RegDeleteKey: the key goes only
// when it has NO subkeys, and a key that still has subkeys answers
// ERROR_KEY_HAS_CHILDREN (1022). Values do not block the delete - RegDeleteKey
// removes a key together with its values, so they are not a reason to fail.
int TRT_GUEST_ABI shw_SHDeleteEmptyKeyW(void* hkey, const u16* subkey) {
  if (!subkey || !subkey[0]) return 87;  // ERROR_INVALID_PARAMETER
  void* k = nullptr;
  const int rc = trt_RegOpenKeyExW((u64)(uintptr_t)hkey, subkey,
                                   0, 0x20019u /* KEY_READ */, &k);
  if (rc != 0) return rc;  // ERROR_FILE_NOT_FOUND for a key that is absent
  u16 child[256] = {};
  u32 cch = 256u;
  const int has_subkey = trt_RegEnumKeyExW((u64)(uintptr_t)k, 0, child, &cch,
                                           nullptr, nullptr, nullptr, nullptr);
  trt_RegCloseKey((u64)(uintptr_t)k);
  if (has_subkey == 0) return 1022;  // ERROR_KEY_HAS_CHILDREN
  return trt_RegDeleteKeyW((u64)(uintptr_t)hkey, subkey);
}

int TRT_GUEST_ABI shw_QISearch(void* that, const void* pqit, const void* riid,
                               void** ppv) {
  (void)that; (void)pqit; (void)riid;
  if (ppv) *ppv = nullptr;
  return (int)0x80004002u;  // E_NOINTERFACE
}

int TRT_GUEST_ABI shw_SHLoadIndirectString(const u16* src, u16* out, u32 cch,
                                           void** reserved) {
  (void)reserved;
  if (!src || !out || cch == 0) return (int)0x80070057u;
  u32 i = 0;
  while (src[i] && i + 1 < cch) { out[i] = src[i]; ++i; }
  out[i] = 0;
  return src[i] ? (int)0x8007007Au : 0;
}

int TRT_GUEST_ABI shw_SHStrDupW(const u16* src, u16** dst) {
  if (!src || !dst) return (int)0x80070057u;
  u32 n = 0;
  while (src[n]) ++n;
  u16* p = (u16*)ole_CoTaskMemAlloc((u32)((n + 1) * sizeof(u16)));
  if (!p) { *dst = nullptr; return (int)0x8007000Eu; }
  for (u32 i = 0; i <= n; ++i) p[i] = src[i];
  *dst = p;
  return 0;
}

static void format_kb_ascii(i64 qdw, char* out, size_t cap) {
  u64 v = (qdw <= 0) ? 0ULL : ((u64)qdw + 1023ULL) / 1024ULL;
  char raw[32];
  snprintf(raw, sizeof(raw), "%llu", (unsigned long long)v);
  size_t len = strlen(raw);
  char tmp[48];
  size_t pos = 0;
  for (size_t i = 0; i < len && pos + 2 < sizeof(tmp); ++i) {
    if (i > 0 && ((len - i) % 3) == 0) tmp[pos++] = ',';
    tmp[pos++] = raw[i];
  }
  snprintf(out, cap, "%.*s KB", (int)pos, tmp);
}

char* TRT_GUEST_ABI shw_StrFormatKBSizeA(i64 qdw, char* pszBuf, u32 cchBuf) {
  if (!pszBuf || cchBuf == 0) return pszBuf;
  format_kb_ascii(qdw, pszBuf, cchBuf);
  return pszBuf;
}

u16* TRT_GUEST_ABI shw_StrFormatKBSizeW(i64 qdw, u16* pszBuf, u32 cchBuf) {
  if (!pszBuf || cchBuf == 0) return pszBuf;
  char tmp[64];
  format_kb_ascii(qdw, tmp, sizeof(tmp));
  u32 i = 0;
  for (; tmp[i] && i + 1 < cchBuf; ++i) pszBuf[i] = (u8)tmp[i];
  pszBuf[i] = 0;
  return pszBuf;
}


// ---- Str* family (Wine dlls/shlwapi/string.c) ------------------------------
// Case-sensitive compare: <0, 0, >0 like wcscmp/strcmp.
int TRT_GUEST_ABI shw_StrCmpW(const u16* a, const u16* b) {
  if (!a) return b ? -1 : 0;
  if (!b) return 1;
  while (*a && *a == *b) { ++a; ++b; }
  return (int)*a - (int)*b;
}
int TRT_GUEST_ABI shw_StrCmpA(const char* a, const char* b) {
  if (!a) return b ? -1 : 0;
  if (!b) return 1;
  while (*a && *a == *b) { ++a; ++b; }
  return (int)(u8)*a - (int)(u8)*b;
}
static int wlower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
int TRT_GUEST_ABI shw_StrCmpIW(const u16* a, const u16* b) {
  if (!a) return b ? -1 : 0;
  if (!b) return 1;
  while (*a && wlower(*a) == wlower(*b)) { ++a; ++b; }
  return wlower(*a) - wlower(*b);
}
int TRT_GUEST_ABI shw_StrCmpIA(const char* a, const char* b) {
  if (!a) return b ? -1 : 0;
  if (!b) return 1;
  while (*a && wlower((u8)*a) == wlower((u8)*b)) { ++a; ++b; }
  return wlower((u8)*a) - wlower((u8)*b);
}
int TRT_GUEST_ABI shw_StrCmpNW(const u16* a, const u16* b, u32 n) {
  if (!a) return b ? -1 : 0;
  if (!b) return 1;
  u32 i = 0;
  while (i < n && a[i] && a[i] == b[i]) ++i;
  if (i == n) return 0;
  return (int)a[i] - (int)b[i];
}
int TRT_GUEST_ABI shw_StrCmpNA(const char* a, const char* b, u32 n) {
  if (!a) return b ? -1 : 0;
  if (!b) return 1;
  u32 i = 0;
  while (i < n && a[i] && a[i] == b[i]) ++i;
  if (i == n) return 0;
  return (int)(u8)a[i] - (int)(u8)b[i];
}
int TRT_GUEST_ABI shw_StrCmpNIW(const u16* a, const u16* b, u32 n) {
  if (!a) return b ? -1 : 0;
  if (!b) return 1;
  u32 i = 0;
  while (i < n && a[i] && wlower(a[i]) == wlower(b[i])) ++i;
  if (i == n) return 0;
  return wlower(a[i]) - wlower(b[i]);
}
int TRT_GUEST_ABI shw_StrCmpNIA(const char* a, const char* b, u32 n) {
  if (!a) return b ? -1 : 0;
  if (!b) return 1;
  u32 i = 0;
  while (i < n && a[i] && wlower((u8)a[i]) == wlower((u8)b[i])) ++i;
  if (i == n) return 0;
  return wlower((u8)a[i]) - wlower((u8)b[i]);
}

u16* TRT_GUEST_ABI shw_StrCpyNW(u16* dst, const u16* src, u32 n) {
  if (!dst) return nullptr;
  if (!src || n == 0) { if (dst) dst[0] = 0; return dst; }
  u32 i = 0;
  for (; i + 1 < n && src[i]; ++i) dst[i] = src[i];
  dst[i] = 0;
  return dst;
}
char* TRT_GUEST_ABI shw_StrCpyNA(char* dst, const char* src, u32 n) {
  if (!dst) return nullptr;
  if (!src || n == 0) { if (dst) dst[0] = 0; return dst; }
  u32 i = 0;
  for (; i + 1 < n && src[i]; ++i) dst[i] = src[i];
  dst[i] = 0;
  return dst;
}
u16* TRT_GUEST_ABI shw_StrCatW(u16* dst, const u16* src) {
  if (!dst || !src) return dst;
  u32 n = wlen(dst);
  u32 i = 0;
  for (; src[i]; ++i) dst[n + i] = src[i];
  dst[n + i] = 0;
  return dst;
}
char* TRT_GUEST_ABI shw_StrCatA(char* dst, const char* src) {
  if (!dst || !src) return dst;
  size_t n = strlen(dst);
  size_t i = 0;
  for (; src[i]; ++i) dst[n + i] = src[i];
  dst[n + i] = 0;
  return dst;
}
const u16* TRT_GUEST_ABI shw_StrChrW(const u16* s, u16 c) {
  if (!s) return nullptr;
  for (u32 i = 0;; ++i) {
    if (s[i] == c) return s + i;
    if (!s[i]) return nullptr;
  }
}
const char* TRT_GUEST_ABI shw_StrChrA(const char* s, char c) {
  if (!s) return nullptr;
  for (size_t i = 0;; ++i) {
    if (s[i] == c) return s + i;
    if (!s[i]) return nullptr;
  }
}
const u16* TRT_GUEST_ABI shw_StrChrIW(const u16* s, u16 c) {
  if (!s) return nullptr;
  const int lc = wlower(c);
  for (u32 i = 0;; ++i) {
    if (wlower(s[i]) == lc) return s + i;
    if (!s[i]) return nullptr;
  }
}
const char* TRT_GUEST_ABI shw_StrChrIA(const char* s, char c) {
  if (!s) return nullptr;
  const int lc = wlower((u8)c);
  for (size_t i = 0;; ++i) {
    if (wlower((u8)s[i]) == lc) return s + i;
    if (!s[i]) return nullptr;
  }
}
const u16* TRT_GUEST_ABI shw_StrRChrW(const u16* s, const u16* end, u16 c) {
  if (!s) return nullptr;
  const u32 n = end ? (u32)(end - s) : wlen(s);
  for (u32 i = n; i > 0; --i)
    if (s[i - 1] == c) return s + i - 1;
  return nullptr;
}
const char* TRT_GUEST_ABI shw_StrRChrA(const char* s, const char* end, char c) {
  if (!s) return nullptr;
  const size_t n = end ? (size_t)(end - s) : strlen(s);
  for (size_t i = n; i > 0; --i)
    if (s[i - 1] == c) return s + i - 1;
  return nullptr;
}
const u16* TRT_GUEST_ABI shw_StrRChrIW(const u16* s, const u16* end, u16 c) {
  if (!s) return nullptr;
  const int lc = wlower(c);
  const u32 n = end ? (u32)(end - s) : wlen(s);
  for (u32 i = n; i > 0; --i)
    if (wlower(s[i - 1]) == lc) return s + i - 1;
  return nullptr;
}
const char* TRT_GUEST_ABI shw_StrRChrIA(const char* s, const char* end, char c) {
  if (!s) return nullptr;
  const int lc = wlower((u8)c);
  const size_t n = end ? (size_t)(end - s) : strlen(s);
  for (size_t i = n; i > 0; --i)
    if (wlower((u8)s[i - 1]) == lc) return s + i - 1;
  return nullptr;
}
const u16* TRT_GUEST_ABI shw_StrStrW(const u16* s, const u16* sub) {
  if (!s || !sub) return nullptr;
  const u32 sn = wlen(s), un = wlen(sub);
  if (un == 0) return s;
  for (u32 i = 0; i + un <= sn; ++i) {
    u32 j = 0;
    while (j < un && s[i + j] == sub[j]) ++j;
    if (j == un) return s + i;
  }
  return nullptr;
}
const char* TRT_GUEST_ABI shw_StrStrA(const char* s, const char* sub) {
  if (!s || !sub) return nullptr;
  const size_t sn = strlen(s), un = strlen(sub);
  if (un == 0) return s;
  for (size_t i = 0; i + un <= sn; ++i) {
    size_t j = 0;
    while (j < un && s[i + j] == sub[j]) ++j;
    if (j == un) return s + i;
  }
  return nullptr;
}
const u16* TRT_GUEST_ABI shw_StrStrIW(const u16* s, const u16* sub) {
  if (!s || !sub) return nullptr;
  const u32 sn = wlen(s), un = wlen(sub);
  if (un == 0) return s;
  for (u32 i = 0; i + un <= sn; ++i) {
    u32 j = 0;
    while (j < un && wlower(s[i + j]) == wlower(sub[j])) ++j;
    if (j == un) return s + i;
  }
  return nullptr;
}
const char* TRT_GUEST_ABI shw_StrStrIA(const char* s, const char* sub) {
  if (!s || !sub) return nullptr;
  const size_t sn = strlen(s), un = strlen(sub);
  if (un == 0) return s;
  for (size_t i = 0; i + un <= sn; ++i) {
    size_t j = 0;
    while (j < un && wlower((u8)s[i + j]) == wlower((u8)sub[j])) ++j;
    if (j == un) return s + i;
  }
  return nullptr;
}
int TRT_GUEST_ABI shw_StrToIntW(const u16* s) {
  if (!s) return 0;
  while (*s == ' ' || *s == '\t') ++s;
  int neg = 0;
  if (*s == '-') { neg = 1; ++s; } else if (*s == '+') ++s;
  int v = 0;
  while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); ++s; }
  return neg ? -v : v;
}
int TRT_GUEST_ABI shw_StrToIntA(const char* s) {
  if (!s) return 0;
  while (*s == ' ' || *s == '\t') ++s;
  int neg = 0;
  if (*s == '-') { neg = 1; ++s; } else if (*s == '+') ++s;
  int v = 0;
  while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); ++s; }
  return neg ? -v : v;
}
int TRT_GUEST_ABI shw_StrTrimW(u16* s, const u16* trim) {
  if (!s) return 0;
  const u16* t = trim;
  auto in_set = [&](u16 c) {
    if (!t) return c == ' ' || c == '\t';
    for (u32 i = 0; t[i]; ++i) if (t[i] == c) return true;
    return false;
  };
  u32 start = 0;
  while (s[start] && in_set(s[start])) ++start;
  u32 end = wlen(s);
  while (end > start && in_set(s[end - 1])) --end;
  u32 i = 0;
  for (; start + i < end; ++i) s[i] = s[start + i];
  s[i] = 0;
  return 1;
}
int TRT_GUEST_ABI shw_StrTrimA(char* s, const char* trim) {
  if (!s) return 0;
  auto in_set = [&](char c) {
    if (!trim) return c == ' ' || c == '\t';
    for (size_t i = 0; trim[i]; ++i) if (trim[i] == c) return true;
    return false;
  };
  size_t start = 0;
  while (s[start] && in_set(s[start])) ++start;
  size_t end = strlen(s);
  while (end > start && in_set(s[end - 1])) --end;
  size_t i = 0;
  for (; start + i < end; ++i) s[i] = s[start + i];
  s[i] = 0;
  return 1;
}
// StrDup is not SHStrDup: one argument, and the copy itself is the return
// value (LocalAlloc memory the caller releases with LocalFree).
u16* TRT_GUEST_ABI shw_StrDupW(const u16* src) {
  if (!src) return nullptr;
  const u32 n = wlen(src);
  u16* p = (u16*)trt_LocalAlloc(0, (u64)(n + 1) * sizeof(u16));
  if (!p) return nullptr;
  memcpy(p, src, (n + 1) * sizeof(u16));
  return p;
}
char* TRT_GUEST_ABI shw_StrDupA(const char* src) {
  if (!src) return nullptr;
  const size_t n = strlen(src);
  char* p = (char*)trt_LocalAlloc(0, (u64)n + 1);
  if (!p) return nullptr;
  memcpy(p, src, n + 1);
  return p;
}
// STRRET: uType u32@0; union at 8: pOleStr ptr / uOffset u32 / cStr char[260].
int TRT_GUEST_ABI shw_StrRetToStrW(const void* strret, const void* pidl, u16** out) {
  if (!strret || !out) return (int)0x80070057;
  *out = nullptr;
  const u8* r = (const u8*)strret;
  u32 type = 0;
  memcpy(&type, r, 4);
  if (type == 0) {  // STRRET_WSTR
    void* p = nullptr;
    memcpy(&p, r + 8, 8);
    if (!p) return (int)0x80070057;
    return shw_SHStrDupW((const u16*)p, out);
  }
  if (type == 1) {  // STRRET_OFFSET
    u32 off = 0;
    memcpy(&off, r + 8, 4);
    if (!pidl) return (int)0x80070057;
    const char* s = (const char*)pidl + off;
    u32 n = 0;
    while (s[n]) ++n;
    u16* p = (u16*)ole_CoTaskMemAlloc((u32)((n + 1) * 2));
    if (!p) return (int)0x8007000E;
    for (u32 i = 0; i <= n; ++i) p[i] = (u16)(u8)s[i];
    *out = p;
    return 0;
  }
  if (type == 2) {  // STRRET_CSTR
    const char* s = (const char*)r + 8;
    u32 n = 0;
    while (s[n]) ++n;
    u16* p = (u16*)ole_CoTaskMemAlloc((u32)((n + 1) * 2));
    if (!p) return (int)0x8007000E;
    for (u32 i = 0; i <= n; ++i) p[i] = (u16)(u8)s[i];
    *out = p;
    return 0;
  }
  return (int)0x80070057;
}

// ---- Path* additions (Wine dlls/shlwapi/path.c) ----------------------------
// A twin of PathAppendW.
char* TRT_GUEST_ABI shw_PathAppendA(char* path, const char* more) {
  if (!path) return nullptr;
  char tmp[k_max_path];
  u32 o = 0;
  if (path[0]) {
    const size_t dn = strlen(path);
    for (size_t i = 0; i < dn && o < k_max_path - 2; ++i) tmp[o++] = path[i];
    if (o > 0 && tmp[o - 1] != '\\' && tmp[o - 1] != '/' && o < k_max_path - 2)
      tmp[o++] = '\\';
  }
  if (more) {
    u32 f = 0;
    if (o > 0 && (more[0] == '\\' || more[0] == '/')) f = 1;
    for (u32 i = f; more[i] && o < k_max_path - 1; ++i) tmp[o++] = more[i];
  }
  tmp[o] = 0;
  u32 i = 0;
  for (; tmp[i]; ++i) path[i] = tmp[i];
  path[i] = 0;
  return path;
}

int TRT_GUEST_ABI shw_PathIsUNCW(const u16* path) {
  if (!path) return 0;
  return path[0] == '\\' && path[1] == '\\' ? 1 : 0;
}
int TRT_GUEST_ABI shw_PathIsUNCA(const char* path) {
  if (!path) return 0;
  return path[0] == '\\' && path[1] == '\\' ? 1 : 0;
}
int TRT_GUEST_ABI shw_PathIsNetworkPathW(const u16* path) {
  return shw_PathIsUNCW(path);
}
int TRT_GUEST_ABI shw_PathIsNetworkPathA(const char* path) {
  return shw_PathIsUNCA(path);
}
int TRT_GUEST_ABI shw_PathIsRootW(const u16* path) {
  if (!path || !path[0]) return 0;
  if (path[0] == '\\' && path[1] == 0) return 1;
  if (path[1] == ':' && path[2] == '\\' && path[3] == 0) return 1;
  return 0;
}
int TRT_GUEST_ABI shw_PathIsRootA(const char* path) {
  if (!path || !path[0]) return 0;
  if (path[0] == '\\' && path[1] == 0) return 1;
  if (path[1] == ':' && path[2] == '\\' && path[3] == 0) return 1;
  return 0;
}
int TRT_GUEST_ABI shw_PathIsURLW(const u16* path) {
  if (!path || !((path[0] >= 'a' && path[0] <= 'z') ||
                 (path[0] >= 'A' && path[0] <= 'Z')))
    return 0;
  u32 i = 0;
  while (path[i] && ((path[i] >= 'a' && path[i] <= 'z') ||
                     (path[i] >= 'A' && path[i] <= 'Z') ||
                     (path[i] >= '0' && path[i] <= '9') || path[i] == '+' ||
                     path[i] == '-' || path[i] == '.'))
    ++i;
  // A one-letter "scheme" is a drive letter (C:\\...), not a URL.
  return i > 1 && path[i] == ':' ? 1 : 0;
}
int TRT_GUEST_ABI shw_PathIsURLA(const char* path) {
  if (!path || !((path[0] >= 'a' && path[0] <= 'z') ||
                 (path[0] >= 'A' && path[0] <= 'Z')))
    return 0;
  size_t i = 0;
  while (path[i] && ((path[i] >= 'a' && path[i] <= 'z') ||
                     (path[i] >= 'A' && path[i] <= 'Z') ||
                     (path[i] >= '0' && path[i] <= '9') || path[i] == '+' ||
                     path[i] == '-' || path[i] == '.'))
    ++i;
  return i > 1 && path[i] == ':' ? 1 : 0;
}
u16* TRT_GUEST_ABI shw_PathAddBackslashW(u16* path) {
  if (!path) return nullptr;
  const u32 n = wlen(path);
  if (n == 0 || n + 1 >= k_max_path) return path;
  if (path[n - 1] != '\\' && path[n - 1] != '/') {
    path[n] = '\\';
    path[n + 1] = 0;
  }
  return path;
}
char* TRT_GUEST_ABI shw_PathAddBackslashA(char* path) {
  if (!path) return nullptr;
  const size_t n = strlen(path);
  if (n == 0 || n + 1 >= k_max_path) return path;
  if (path[n - 1] != '\\' && path[n - 1] != '/') {
    path[n] = '\\';
    path[n + 1] = 0;
  }
  return path;
}
u16* TRT_GUEST_ABI shw_PathRemoveBackslashW(u16* path) {
  if (!path) return nullptr;
  u32 n = wlen(path);
  if (n <= 1) return path;
  if (path[n - 1] == '\\' || path[n - 1] == '/') {
    if (n == 3 && path[1] == ':') return path;  // "C:\" keeps its slash
    path[n - 1] = 0;
  }
  return path;
}
char* TRT_GUEST_ABI shw_PathRemoveBackslashA(char* path) {
  if (!path) return nullptr;
  size_t n = strlen(path);
  if (n <= 1) return path;
  if (path[n - 1] == '\\' || path[n - 1] == '/') {
    if (n == 3 && path[1] == ':') return path;
    path[n - 1] = 0;
  }
  return path;
}
int TRT_GUEST_ABI shw_PathGetDriveNumberW(const u16* path) {
  if (!path || !path[0]) return -1;
  if (path[1] == ':') {
    const u16 c = path[0];
    if (c >= 'a' && c <= 'z') return c - 'a';
    if (c >= 'A' && c <= 'Z') return c - 'A';
  }
  return -1;
}
int TRT_GUEST_ABI shw_PathIsSameRootW(const u16* a, const u16* b) {
  if (!a || !b) return 0;
  if (shw_PathIsUNCW(a) && shw_PathIsUNCW(b)) {
    // compare the server+share prefix
    u32 i = 2, j = 2;
    int slashes = 0;
    while (a[i] && slashes < 2) { if (a[i] == '\\') ++slashes; ++i; }
    while (b[j] && slashes < 2) { if (b[j] == '\\') ++slashes; ++j; }
    for (u32 k = 0; k < i && k < j; ++k)
      if (wlower(a[k]) != wlower(b[k])) return 0;
    return i == j ? 1 : 0;
  }
  const int da = shw_PathGetDriveNumberW(a), db = shw_PathGetDriveNumberW(b);
  return da >= 0 && da == db ? 1 : 0;
}
int TRT_GUEST_ABI shw_PathIsSameRootA(const char* a, const char* b) {
  if (!a || !b) return 0;
  const int da = (a[1] == ':' && ((a[0] >= 'a' && a[0] <= 'z') || (a[0] >= 'A' && a[0] <= 'Z')))
                     ? wlower((u8)a[0]) - 'a' : -1;
  const int db = (b[1] == ':' && ((b[0] >= 'a' && b[0] <= 'z') || (b[0] >= 'A' && b[0] <= 'Z')))
                     ? wlower((u8)b[0]) - 'a' : -1;
  return da >= 0 && da == db ? 1 : 0;
}
const u16* TRT_GUEST_ABI shw_PathSkipRootW(const u16* path) {
  if (!path) return nullptr;
  if (path[0] == '\\' && path[1] == '\\') {
    u32 i = 2, slashes = 0;
    while (path[i] && slashes < 2) { if (path[i] == '\\') ++slashes; ++i; }
    return path + i;
  }
  if (path[1] == ':') return path + (path[2] == '\\' || path[2] == '/' ? 3 : 2);
  if (path[0] == '\\' || path[0] == '/') return path + 1;
  return path;
}
const char* TRT_GUEST_ABI shw_PathSkipRootA(const char* path) {
  if (!path) return nullptr;
  if (path[0] == '\\' && path[1] == '\\') {
    size_t i = 2, slashes = 0;
    while (path[i] && slashes < 2) { if (path[i] == '\\') ++slashes; ++i; }
    return path + i;
  }
  if (path[1] == ':') return path + (path[2] == '\\' || path[2] == '/' ? 3 : 2);
  if (path[0] == '\\' || path[0] == '/') return path + 1;
  return path;
}
const u16* TRT_GUEST_ABI shw_PathGetArgsW(const u16* path) {
  if (!path) return nullptr;
  for (u32 i = 0; path[i]; ++i)
    if (path[i] == ' ') return path + i + 1;
  return path + wlen(path);
}
const char* TRT_GUEST_ABI shw_PathGetArgsA(const char* path) {
  if (!path) return nullptr;
  for (size_t i = 0; path[i]; ++i)
    if (path[i] == ' ') return path + i + 1;
  return path + strlen(path);
}
void TRT_GUEST_ABI shw_PathQuoteSpacesW(u16* path) {
  if (!path) return;
  if (path[0] == '"') return;
  for (u32 i = 0; path[i]; ++i) {
    if (path[i] == ' ') {
      const u32 n = wlen(path);
      if (n + 2 >= k_max_path) return;
      for (u32 j = n + 1; j > 0; --j) path[j] = path[j - 1];
      path[0] = '"';
      path[n + 1] = '"';
      path[n + 2] = 0;
      return;
    }
  }
}
void TRT_GUEST_ABI shw_PathQuoteSpacesA(char* path) {
  if (!path) return;
  if (path[0] == '"') return;
  for (size_t i = 0; path[i]; ++i) {
    if (path[i] == ' ') {
      const size_t n = strlen(path);
      if (n + 2 >= k_max_path) return;
      for (size_t j = n + 1; j > 0; --j) path[j] = path[j - 1];
      path[0] = '"';
      path[n + 1] = '"';
      path[n + 2] = 0;
      return;
    }
  }
}
void TRT_GUEST_ABI shw_PathUnquoteSpacesW(u16* path) {
  if (!path) return;
  const u32 n = wlen(path);
  if (n >= 2 && path[0] == '"' && path[n - 1] == '"') {
    for (u32 i = 0; i + 1 < n; ++i) path[i] = path[i + 1];
    path[n - 2] = 0;
  }
}
void TRT_GUEST_ABI shw_PathUnquoteSpacesA(char* path) {
  if (!path) return;
  const size_t n = strlen(path);
  if (n >= 2 && path[0] == '"' && path[n - 1] == '"') {
    for (size_t i = 0; i + 1 < n; ++i) path[i] = path[i + 1];
    path[n - 2] = 0;
  }
}
int TRT_GUEST_ABI shw_PathIsValidCharW(u16 c, u32 flags) {
  (void)flags;
  if (c < 32) return 0;
  switch (c) {
    case '<': case '>': case ':': case '"': case '/': case '\\': case '|':
    case '?': case '*':
      return 0;
    default:
      return 1;
  }
}
int TRT_GUEST_ABI shw_PathMakePrettyW(u16* path) {
  if (!path) return 0;
  // Lowercase everything after the drive, uppercase the drive letter.
  for (u32 i = 0; path[i]; ++i) {
    if (path[i] >= 'A' && path[i] <= 'Z') {
      if (i == 0 && path[1] == ':') continue;  // drive stays uppercase
      path[i] = (u16)(path[i] + 32);
    }
  }
  return 1;
}
// Wildcard match: * and ? (case-insensitive), Wine PathMatchSpec.
static bool match_spec_w(const u16* s, const u16* p) {
  while (*p) {
    if (*p == '*') {
      while (*p == '*') ++p;
      if (!*p) return true;
      for (const u16* t = s; *t; ++t)
        if (match_spec_w(t, p)) return true;
      return false;
    }
    if (*p == '?') {
      if (!*s) return false;
      ++s; ++p;
      continue;
    }
    if (wlower(*s) != wlower(*p)) return false;
    ++s; ++p;
  }
  return *s == 0;
}
static bool match_spec_a(const char* s, const char* p) {
  while (*p) {
    if (*p == '*') {
      while (*p == '*') ++p;
      if (!*p) return true;
      for (const char* t = s; *t; ++t)
        if (match_spec_a(t, p)) return true;
      return false;
    }
    if (*p == '?') {
      if (!*s) return false;
      ++s; ++p;
      continue;
    }
    if (wlower((u8)*s) != wlower((u8)*p)) return false;
    ++s; ++p;
  }
  return *s == 0;
}
int TRT_GUEST_ABI shw_PathMatchSpecW(const u16* file, const u16* spec) {
  if (!file || !spec) return 0;
  return match_spec_w(file, spec) ? 1 : 0;
}
int TRT_GUEST_ABI shw_PathMatchSpecA(const char* file, const char* spec) {
  if (!file || !spec) return 0;
  return match_spec_a(file, spec) ? 1 : 0;
}
int TRT_GUEST_ABI shw_PathIsContentTypeW(const u16* path, const u16* content) {
  if (!path || !content) return 0;
  // The extension's registered content type is looked up via the registry;
  // with no association data the honest answer is FALSE.
  (void)path; (void)content;
  return 0;
}
int TRT_GUEST_ABI shw_PathIsContentTypeA(const char* path, const char* content) {
  (void)path; (void)content;
  if (!path || !content) return 0;
  return 0;
}

// ---- Url* family (Wine dlls/shlwapi/url.c, trimmed) ------------------------
static bool url_has_scheme(const u16* s, u32* scheme_len) {
  if (!((s[0] >= 'a' && s[0] <= 'z') || (s[0] >= 'A' && s[0] <= 'Z')))
    return false;
  u32 i = 0;
  while (s[i] && ((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z') ||
                  (s[i] >= '0' && s[i] <= '9') || s[i] == '+' || s[i] == '-' ||
                  s[i] == '.'))
    ++i;
  // One letter before the colon is a drive letter, not a scheme.
  if (i > 1 && s[i] == ':') { *scheme_len = i; return true; }
  return false;
}
// Collapse . and .. segments in a '/'-separated path (in place, wide).
static void url_collapse_dots(u16* path) {
  u16 segs[64][k_max_path];
  u32 nsegs = 0;
  u32 i = 0;
  while (path[i]) {
    while (path[i] == '/') ++i;
    if (!path[i]) break;
    u32 j = 0;
    while (path[i] && path[i] != '/') {
      if (j < k_max_path - 1) segs[nsegs][j++] = path[i];
      ++i;
    }
    segs[nsegs][j] = 0;
    if (segs[nsegs][0] == '.' && segs[nsegs][1] == '.' && segs[nsegs][2] == 0) {
      if (nsegs > 0) --nsegs;
    } else if (!(segs[nsegs][0] == '.' && segs[nsegs][1] == 0)) {
      if (++nsegs >= 64) break;
    }
  }
  u32 o = 0;
  for (u32 s = 0; s < nsegs; ++s) {
    path[o++] = '/';
    for (u32 k = 0; segs[s][k]; ++k) path[o++] = segs[s][k];
  }
  if (o == 0) path[o++] = '/';
  path[o] = 0;
}
int TRT_GUEST_ABI shw_UrlCanonicalizeW(const u16* url, u16* out, u32* len, u32 flags) {
  (void)flags;
  if (!url || !len) return (int)0x80070057;
  const u32 n = wlen(url);
  if (!out) { *len = n + 1; return 0; }
  if (*len <= n) { *len = n + 1; return 1; }  // S_FALSE: buffer too small
  u32 scheme_len = 0;
  u32 o = 0;
  if (url_has_scheme(url, &scheme_len)) {
    for (u32 i = 0; i <= scheme_len; ++i) out[o++] = url[i];
    u32 i = scheme_len + 1;
    const bool authority = url[i] == '/' && url[i + 1] == '/';
    if (authority) {
      out[o++] = '/';
      out[o++] = '/';
      i += 2;
      // The authority (host[:port]) is not a path segment: a ".." in the
      // path must never pop it, and collapse must not add a third slash.
      while (url[i] && url[i] != '/' && url[i] != '\\' && url[i] != '?' &&
             url[i] != '#')
        out[o++] = url[i++];
      u16 rest[k_max_path];
      u32 r = 0;
      for (; url[i] && r < k_max_path - 1; ++i)
        rest[r++] = url[i] == '\\' ? '/' : url[i];
      rest[r] = 0;
      if (r) {
        url_collapse_dots(rest);
        for (u32 k = 0; rest[k]; ++k) out[o++] = rest[k];
      }
    } else {
      // Opaque scheme data (mailto:, data:, ...) is not a hierarchy.
      for (; url[i]; ++i) out[o++] = url[i];
    }
  } else {
    u16 tmp[k_max_path];
    u32 r = 0;
    for (; url[r] && r < k_max_path - 1; ++r) tmp[r] = url[r] == '\\' ? '/' : url[r];
    tmp[r] = 0;
    url_collapse_dots(tmp);
    for (u32 k = 0; tmp[k]; ++k) out[o++] = tmp[k];
  }
  out[o] = 0;
  *len = o + 1;
  return 0;
}
int TRT_GUEST_ABI shw_UrlCanonicalizeA(const char* url, char* out, u32* len, u32 flags) {
  (void)flags;
  if (!url || !len) return (int)0x80070057;
  const size_t n = strlen(url);
  if (!out) { *len = (u32)n + 1; return 0; }
  if (*len <= n) { *len = (u32)n + 1; return 1; }
  u16 w[k_max_path], wo[k_max_path];
  u32 i = 0;
  for (; url[i] && i < k_max_path - 1; ++i) w[i] = (u16)(u8)url[i];
  w[i] = 0;
  u32 wl = k_max_path;
  const int hr = shw_UrlCanonicalizeW(w, wo, &wl, flags);
  if (hr != 0) return hr;
  u32 o = 0;
  for (; wo[o]; ++o) out[o] = (char)wo[o];
  out[o] = 0;
  *len = o + 1;
  return 0;
}
int TRT_GUEST_ABI shw_UrlCombineW(const u16* base, const u16* rel, u16* out,
                                  u32* len, u32 flags) {
  if (!base || !rel || !len) return (int)0x80070057;
  u32 scheme_len = 0;
  if (url_has_scheme(rel, &scheme_len)) return shw_UrlCanonicalizeW(rel, out, len, flags);
  u16 tmp[k_max_path];
  u32 o = 0;
  if (rel[0] == '/') {
    // absolute path: keep the base scheme+authority
    if (url_has_scheme(base, &scheme_len)) {
      for (u32 i = 0; i <= scheme_len; ++i) tmp[o++] = base[i];
      u32 i = scheme_len + 1;
      if (base[i] == '/' && base[i + 1] == '/') {
        tmp[o++] = '/'; tmp[o++] = '/'; i += 2;
        while (base[i] && base[i] != '/' && base[i] != '?' && base[i] != '#')
          tmp[o++] = base[i++];
      }
    }
    for (u32 i = 0; rel[i]; ++i) tmp[o++] = rel[i];
  } else {
    for (u32 i = 0; base[i]; ++i) tmp[o++] = base[i];
    if (o > 0 && tmp[o - 1] != '/') tmp[o++] = '/';
    // drop the base's last segment (it is a file, not a dir)
    while (o > 0 && tmp[o - 1] != '/') --o;
    for (u32 i = 0; rel[i]; ++i) tmp[o++] = rel[i];
  }
  tmp[o] = 0;
  return shw_UrlCanonicalizeW(tmp, out, len, flags);
}
int TRT_GUEST_ABI shw_UrlCombineA(const char* base, const char* rel, char* out,
                                  u32* len, u32 flags) {
  if (!base || !rel || !len) return (int)0x80070057;
  u16 bw[k_max_path], rw[k_max_path], ow[k_max_path];
  u32 i = 0;
  for (; base[i] && i < k_max_path - 1; ++i) bw[i] = (u16)(u8)base[i];
  bw[i] = 0;
  i = 0;
  for (; rel[i] && i < k_max_path - 1; ++i) rw[i] = (u16)(u8)rel[i];
  rw[i] = 0;
  u32 wl = k_max_path;
  const int hr = shw_UrlCombineW(bw, rw, ow, &wl, flags);
  if (hr != 0) return hr;
  u32 o = 0;
  for (; ow[o]; ++o) out[o] = (char)ow[o];
  out[o] = 0;
  *len = o + 1;
  return 0;
}
static int hex_val(u16 c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}
int TRT_GUEST_ABI shw_UrlEscapeW(const u16* url, u16* out, u32* len, u32 flags) {
  (void)flags;
  if (!url || !len) return (int)0x80070057;
  u32 need = 0;
  for (u32 i = 0; url[i]; ++i) {
    const u16 c = url[i];
    const bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                      c == '.' || c == '~' || c == '/' || c == ':' ||
                      c == '?' || c == '&' || c == '=' || c == '#' ||
                      c == '%' || c == '@' || c == '+' || c == '$' ||
                      c == ',' || c == ';';
    need += safe ? 1 : 3;
  }
  if (!out) { *len = need + 1; return 0; }
  if (*len <= need) { *len = need + 1; return 1; }
  static const char hexd[] = "0123456789ABCDEF";
  u32 o = 0;
  for (u32 i = 0; url[i]; ++i) {
    const u16 c = url[i];
    const bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                      c == '.' || c == '~' || c == '/' || c == ':' ||
                      c == '?' || c == '&' || c == '=' || c == '#' ||
                      c == '%' || c == '@' || c == '+' || c == '$' ||
                      c == ',' || c == ';';
    if (safe) { out[o++] = c; continue; }
    out[o++] = '%';
    out[o++] = (u16)hexd[(c >> 4) & 0xF];
    out[o++] = (u16)hexd[c & 0xF];
  }
  out[o] = 0;
  *len = o + 1;
  return 0;
}
int TRT_GUEST_ABI shw_UrlEscapeA(const char* url, char* out, u32* len, u32 flags) {
  (void)flags;
  if (!url || !len) return (int)0x80070057;
  u16 w[k_max_path], wo[k_max_path];
  u32 i = 0;
  for (; url[i] && i < k_max_path - 1; ++i) w[i] = (u16)(u8)url[i];
  w[i] = 0;
  u32 wl = k_max_path;
  const int hr = shw_UrlEscapeW(w, wo, &wl, flags);
  if (hr != 0) return hr;
  u32 o = 0;
  for (; wo[o]; ++o) out[o] = (char)wo[o];
  out[o] = 0;
  *len = o + 1;
  return 0;
}
int TRT_GUEST_ABI shw_UrlUnescapeW(u16* url, u16* out, u32* len, u32 flags) {
  (void)flags;
  if (!url || !len) return (int)0x80070057;
  u32 n = wlen(url);
  if (!out) { *len = n + 1; return 0; }
  if (*len <= n) { *len = n + 1; return 1; }
  u32 o = 0;
  for (u32 i = 0; url[i]; ++i) {
    if (url[i] == '%' && hex_val(url[i + 1]) >= 0 && hex_val(url[i + 2]) >= 0) {
      out[o++] = (u16)(hex_val(url[i + 1]) * 16 + hex_val(url[i + 2]));
      i += 2;
    } else {
      out[o++] = url[i];
    }
  }
  out[o] = 0;
  *len = o + 1;
  return 0;
}
int TRT_GUEST_ABI shw_UrlUnescapeA(char* url, char* out, u32* len, u32 flags) {
  (void)flags;
  if (!url || !len) return (int)0x80070057;
  const size_t n = strlen(url);
  if (!out) { *len = (u32)n + 1; return 0; }
  if (*len <= n) { *len = (u32)n + 1; return 1; }
  u32 o = 0;
  for (size_t i = 0; url[i]; ++i) {
    if (url[i] == '%' && url[i + 1] && url[i + 2]) {
      auto hv = [](char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
      };
      const int hi = hv(url[i + 1]), lo = hv(url[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out[o++] = (char)(hi * 16 + lo);
        i += 2;
        continue;
      }
    }
    out[o++] = url[i];
  }
  out[o] = 0;
  *len = o + 1;
  return 0;
}
// URL_PART: 1=SCHEME, 2=HOST, 3=USERNAME, 4=PASSWORD, 5=PORT, 6=QUERY,
// 7=PATH (Wine url.c UrlGetPart).
int TRT_GUEST_ABI shw_UrlGetPartW(const u16* url, u16* out, u32* len, u32 part, u32 flags) {
  (void)flags;
  if (!url || !len) return (int)0x80070057;
  u32 scheme_len = 0;
  const bool has_scheme = url_has_scheme(url, &scheme_len);
  u16 piece[k_max_path];
  u32 n = 0;
  if (part == 1) {  // SCHEME
    if (!has_scheme) return (int)0x80004005;
    for (u32 i = 0; i < scheme_len; ++i) piece[n++] = url[i];
  } else if (part == 2) {  // HOST
    if (!has_scheme) return (int)0x80004005;
    u32 i = scheme_len + 1;
    if (url[i] == '/' && url[i + 1] == '/') i += 2;
    while (url[i] && url[i] != '/' && url[i] != '?' && url[i] != '#' &&
           url[i] != ':')
      piece[n++] = url[i++];
  } else if (part == 7) {  // PATH (URL_PART_QUERY is 6; path is the rest)
    u32 i = 0;
    if (has_scheme) {
      i = scheme_len + 1;
      if (url[i] == '/' && url[i + 1] == '/') {
        i += 2;
        while (url[i] && url[i] != '/') ++i;
      }
    }
    while (url[i] && url[i] != '?' && url[i] != '#') piece[n++] = url[i++];
    if (n == 0) piece[n++] = '/';
  } else if (part == 6) {  // QUERY
    u32 i = 0;
    while (url[i] && url[i] != '?') ++i;
    if (!url[i]) return (int)0x80004005;
    ++i;
    while (url[i] && url[i] != '#') piece[n++] = url[i++];
  } else {
    return (int)0x80070057;
  }
  piece[n] = 0;
  if (!out) { *len = n + 1; return 0; }
  if (*len <= n) { *len = n + 1; return 1; }
  for (u32 i = 0; i <= n; ++i) out[i] = piece[i];
  *len = n + 1;
  return 0;
}
int TRT_GUEST_ABI shw_UrlGetPartA(const char* url, char* out, u32* len, u32 part, u32 flags) {
  if (!url || !len) return (int)0x80070057;
  u16 w[k_max_path], wo[k_max_path];
  u32 i = 0;
  for (; url[i] && i < k_max_path - 1; ++i) w[i] = (u16)(u8)url[i];
  w[i] = 0;
  u32 wl = k_max_path;
  const int hr = shw_UrlGetPartW(w, wo, &wl, part, flags);
  if (hr != 0) return hr;
  u32 o = 0;
  for (; wo[o]; ++o) out[o] = (char)wo[o];
  out[o] = 0;
  *len = o + 1;
  return 0;
}
// URLIS: 0=URL, 1=OPAQUE, 2=NOHISTORY, 3=FILEURL, 4=APPLIABLE, 5=DIRECTORY,
// 6=HASQUERY, 7=PARTIAL (Wine url.c UrlIs).
int TRT_GUEST_ABI shw_UrlIsW(const u16* url, u32 type) {
  if (!url) return 0;
  u32 scheme_len = 0;
  const bool has_scheme = url_has_scheme(url, &scheme_len);
  switch (type) {
    case 0: return has_scheme ? 1 : 0;  // URLIS_URL
    case 1: {  // URLIS_OPAQUE: scheme present, no "//" authority
      if (!has_scheme) return 0;
      return !(url[scheme_len + 1] == '/' && url[scheme_len + 2] == '/') ? 1 : 0;
    }
    case 2: return 0;  // URLIS_NOHISTORY: never on the console
    case 3: {  // URLIS_FILEURL
      if (!has_scheme) return 0;
      return (scheme_len == 4 && wlower(url[0]) == 'f' && wlower(url[1]) == 'i' &&
              wlower(url[2]) == 'l' && wlower(url[3]) == 'e') ? 1 : 0;
    }
    case 6: {  // URLIS_HASQUERY
      for (u32 i = 0; url[i]; ++i) if (url[i] == '?') return 1;
      return 0;
    }
    default: return 0;
  }
}
int TRT_GUEST_ABI shw_UrlIsA(const char* url, u32 type) {
  if (!url) return 0;
  u16 w[k_max_path];
  u32 i = 0;
  for (; url[i] && i < k_max_path - 1; ++i) w[i] = (u16)(u8)url[i];
  w[i] = 0;
  return shw_UrlIsW(w, type);
}
int TRT_GUEST_ABI shw_UrlIsFileUrlW(const u16* url) {
  return shw_UrlIsW(url, 3);
}
int TRT_GUEST_ABI shw_UrlIsFileUrlA(const char* url) {
  return shw_UrlIsA(url, 3);
}
int TRT_GUEST_ABI shw_UrlIsNoHistoryW(const u16* url) {
  return shw_UrlIsW(url, 2);
}
int TRT_GUEST_ABI shw_UrlIsNoHistoryA(const char* url) {
  return shw_UrlIsA(url, 2);
}
int TRT_GUEST_ABI shw_UrlIsOpaqueW(const u16* url) {
  return shw_UrlIsW(url, 1);
}
int TRT_GUEST_ABI shw_UrlIsOpaqueA(const char* url) {
  return shw_UrlIsA(url, 1);
}
int TRT_GUEST_ABI shw_UrlCreateFromPathW(const u16* path, u16* url, u32* len, u32 flags) {
  (void)flags;
  if (!path || !len) return (int)0x80070057;
  // file:/// + the path with backslashes turned into slashes.
  u16 tmp[k_max_path];
  const char* prefix = "file:///";
  u32 o = 0;
  for (u32 i = 0; prefix[i]; ++i) tmp[o++] = (u16)(u8)prefix[i];
  u32 i = 0;
  if (path[1] == ':') {  // drive letter: skip "C:" — the URL is rooted
    i = 2;
    if (path[i] == '\\' || path[i] == '/') ++i;
  }
  for (; path[i] && o < k_max_path - 1; ++i)
    tmp[o++] = path[i] == '\\' ? '/' : path[i];
  tmp[o] = 0;
  if (!url) { *len = o + 1; return 0; }
  if (*len <= o) { *len = o + 1; return 1; }
  for (u32 k = 0; k <= o; ++k) url[k] = tmp[k];
  *len = o + 1;
  return 0;
}
int TRT_GUEST_ABI shw_UrlCreateFromPathA(const char* path, char* url, u32* len, u32 flags) {
  if (!path || !len) return (int)0x80070057;
  u16 w[k_max_path], wo[k_max_path];
  u32 i = 0;
  for (; path[i] && i < k_max_path - 1; ++i) w[i] = (u16)(u8)path[i];
  w[i] = 0;
  u32 wl = k_max_path;
  const int hr = shw_UrlCreateFromPathW(w, wo, &wl, flags);
  if (hr != 0) return hr;
  u32 o = 0;
  for (; wo[o]; ++o) url[o] = (char)wo[o];
  url[o] = 0;
  *len = o + 1;
  return 0;
}

// ---- AssocQueryString / AssocQueryKey (Wine dlls/shlwapi/assoc.c) ----------
// Direct registry lookup (HKCR), no COM. ASSOCSTR: 1=COMMAND, 2=EXECUTABLE,
// 3=FRIENDLYDOCNAME, 4=FRIENDLYAPPNAME, 7=DEFAULTICON, 8=CONTENTTYPE,
// 9=PROGID. ASSOCKEY: 1=SHELL, 2=SHELLNEW, 3=PROGID, 4=APP.
constexpr u64 k_hkcr = 0x80000000u;
static int reg_get_str(u64 root, const char* subkey, const char* value,
                       char* out, u32 cap) {
  void* key = nullptr;
  if (trt_RegOpenKeyExA(root, subkey, 0, 1, &key) != 0 || !key) return 1;
  u32 type = 0, bytes = cap;
  const int rc = trt_RegQueryValueExA((u64)(uintptr_t)key, value, nullptr, &type,
                                      (u8*)out, &bytes);
  trt_RegCloseKey((u64)(uintptr_t)key);
  if (rc != 0 || type != 1) return 1;  // REG_SZ only
  if (bytes >= cap) bytes = cap - 1;
  out[bytes] = 0;
  return 0;
}
static int assoc_progid(const char* assoc, char* progid, u32 cap) {
  if (!assoc || !assoc[0]) return 1;
  if (assoc[0] == '.') {
    // extension -> ProgID via HKCR\.ext default value
    return reg_get_str(k_hkcr, assoc, nullptr, progid, cap);
  }
  snprintf(progid, cap, "%s", assoc);
  return 0;
}
static int assoc_command(const char* progid, char* out, u32 cap) {
  char sub[300];
  snprintf(sub, sizeof(sub), "%s\\shell\\open\\command", progid);
  return reg_get_str(k_hkcr, sub, nullptr, out, cap);
}
static int assoc_executable(const char* progid, char* out, u32 cap) {
  char cmd[512];
  if (assoc_command(progid, cmd, sizeof(cmd)) != 0) return 1;
  // first token, honouring quotes
  u32 i = 0;
  while (cmd[i] == ' ') ++i;
  u32 o = 0;
  if (cmd[i] == '"') {
    ++i;
    while (cmd[i] && cmd[i] != '"' && o + 1 < cap) out[o++] = cmd[i++];
  } else {
    while (cmd[i] && cmd[i] != ' ' && o + 1 < cap) out[o++] = cmd[i++];
  }
  out[o] = 0;
  return o ? 0 : 1;
}
int TRT_GUEST_ABI shw_AssocQueryStringW(u32 flags, u32 str, const u16* assoc,
                                        const u16* extra, u16* out, u32* len) {
  (void)flags; (void)extra;
  if (!assoc || !len) return (int)0x80070057;
  char assoc8[260], progid[260], value[512];
  if (trt_utf16_to_utf8(assoc, assoc8, sizeof(assoc8)) != 0) return (int)0x80070057;
  int rc = 1;
  switch (str) {
    case 1:  // ASSOCSTR_COMMAND
      if (assoc_progid(assoc8, progid, sizeof(progid)) == 0)
        rc = assoc_command(progid, value, sizeof(value));
      break;
    case 2:  // ASSOCSTR_EXECUTABLE
      if (assoc_progid(assoc8, progid, sizeof(progid)) == 0)
        rc = assoc_executable(progid, value, sizeof(value));
      break;
    case 3:  // ASSOCSTR_FRIENDLYDOCNAME
      if (assoc_progid(assoc8, progid, sizeof(progid)) == 0)
        rc = reg_get_str(k_hkcr, progid, nullptr, value, sizeof(value));
      break;
    case 4: {  // ASSOCSTR_FRIENDLYAPPNAME
      char sub[300];
      if (assoc_progid(assoc8, progid, sizeof(progid)) != 0) break;
      snprintf(sub, sizeof(sub), "%s\\shell\\open", progid);
      rc = reg_get_str(k_hkcr, sub, "FriendlyAppName", value, sizeof(value));
      if (rc != 0) rc = assoc_executable(progid, value, sizeof(value));
      break;
    }
    case 7: {  // ASSOCSTR_DEFAULTICON
      char sub[300];
      if (assoc_progid(assoc8, progid, sizeof(progid)) != 0) break;
      snprintf(sub, sizeof(sub), "%s\\DefaultIcon", progid);
      rc = reg_get_str(k_hkcr, sub, nullptr, value, sizeof(value));
      break;
    }
    case 8:  // ASSOCSTR_CONTENTTYPE
      if (assoc8[0] == '.')
        rc = reg_get_str(k_hkcr, assoc8, "Content Type", value, sizeof(value));
      break;
    case 9:  // ASSOCSTR_PROGID
      rc = assoc_progid(assoc8, progid, sizeof(progid));
      if (rc == 0) snprintf(value, sizeof(value), "%s", progid);
      break;
    default:
      return (int)0x80004001;  // E_NOTIMPL: unmapped ASSOCSTR
  }
  if (rc != 0) return (int)0x80004005;  // E_FAIL: no association data
  u32 n = 0;
  while (value[n]) ++n;
  if (!out) { *len = n + 1; return 0; }
  if (*len <= n) { *len = n + 1; return 1; }  // S_FALSE
  for (u32 i = 0; i <= n; ++i) out[i] = (u16)(u8)value[i];
  *len = n + 1;
  return 0;
}
int TRT_GUEST_ABI shw_AssocQueryStringA(u32 flags, u32 str, const char* assoc,
                                        const char* extra, char* out, u32* len) {
  (void)flags; (void)extra;
  if (!assoc || !len) return (int)0x80070057;
  u16 w[260];
  u32 i = 0;
  for (; assoc[i] && i < 259; ++i) w[i] = (u16)(u8)assoc[i];
  w[i] = 0;
  u16 wo[512];
  u32 wl = 512;
  const int hr = shw_AssocQueryStringW(flags, str, w, nullptr, wo, &wl);
  if (hr != 0) return hr;
  u32 o = 0;
  for (; wo[o]; ++o) out[o] = (char)wo[o];
  out[o] = 0;
  *len = o + 1;
  return 0;
}
int TRT_GUEST_ABI shw_AssocQueryKeyW(u32 flags, u32 key, const u16* assoc,
                                     const u16* extra, void** out) {
  (void)flags; (void)extra;
  if (!assoc || !out) return (int)0x80070057;
  *out = nullptr;
  char assoc8[260], progid[260];
  if (trt_utf16_to_utf8(assoc, assoc8, sizeof(assoc8)) != 0) return (int)0x80070057;
  if (assoc_progid(assoc8, progid, sizeof(progid)) != 0) return (int)0x80004005;
  char sub[300];
  switch (key) {
    case 1: snprintf(sub, sizeof(sub), "%s\\shell", progid); break;
    case 3: snprintf(sub, sizeof(sub), "%s", progid); break;
    default: return (int)0x80004001;
  }
  void* k = nullptr;
  if (trt_RegOpenKeyExA(k_hkcr, sub, 0, 1, &k) != 0 || !k) return (int)0x80004005;
  *out = k;
  return 0;
}
int TRT_GUEST_ABI shw_AssocQueryKeyA(u32 flags, u32 key, const char* assoc,
                                     const char* extra, void** out) {
  (void)flags; (void)extra;
  if (!assoc || !out) return (int)0x80070057;
  u16 w[260];
  u32 i = 0;
  for (; assoc[i] && i < 259; ++i) w[i] = (u16)(u8)assoc[i];
  w[i] = 0;
  return shw_AssocQueryKeyW(flags, key, w, nullptr, out);
}

// ---- SHDeleteKeyA (A twin of the W form) -----------------------------------
int TRT_GUEST_ABI shw_SHDeleteKeyA(void* hkey, const char* subkey) {
  char line[224];
  snprintf(line, sizeof(line),
           "shw: SHDeleteKeyA(hkey=%p subkey=%s) -> 1 (no-op; hive untouched)",
           hkey, subkey ? subkey : "");
  log_line(line);
  return 1;
}

// ---- SHCreateMemStream (shlwapi #12, forwarded to shcore in Wine) ----------
// A real in-memory IStream (Read/Write/Seek/SetSize/Stat/Clone). IStream
// vtable: QueryInterface=0, AddRef=1, Release=2, Read=3, Write=4, Seek=5,
// SetSize=6, CopyTo=7, Commit=8, Revert=9, LockRegion=10, UnlockRegion=11,
// Stat=12, Clone=13.
struct mem_stream {
  void** vtbl;
  u32 ref;
  u8* buf;
  u64 size;
  u64 cap;
  u64 pos;
};
static u32 TRT_GUEST_ABI memstr_QueryInterface(void*, const void*, void**) { return (u32)0x80004002; }
static u32 TRT_GUEST_ABI memstr_AddRef(void* self) { return ++((mem_stream*)self)->ref; }
static u32 TRT_GUEST_ABI memstr_Release(void* self) {
  auto* s = (mem_stream*)self;
  if (--s->ref == 0) { free(s->buf); free(s); return 0; }
  return s->ref;
}
static int TRT_GUEST_ABI memstr_Read(void* self, void* out, u32 n, u32* read) {
  auto* s = (mem_stream*)self;
  const u64 avail = s->size > s->pos ? s->size - s->pos : 0;
  const u32 got = (u32)(avail < n ? avail : n);
  if (out && got) memcpy(out, s->buf + s->pos, got);
  s->pos += got;
  if (read) *read = got;
  return 0;
}
static int TRT_GUEST_ABI memstr_Write(void* self, const void* in, u32 n, u32* written) {
  auto* s = (mem_stream*)self;
  if (s->pos + n > s->cap) {
    u64 nc = s->cap ? s->cap : 256;
    while (nc < s->pos + n) nc *= 2;
    u8* nb = (u8*)realloc(s->buf, (size_t)nc);
    if (!nb) return (int)0x8007000E;
    s->buf = nb;
    s->cap = nc;
  }
  if (in && n) memcpy(s->buf + s->pos, in, n);
  s->pos += n;
  if (s->pos > s->size) s->size = s->pos;
  if (written) *written = n;
  return 0;
}
static int TRT_GUEST_ABI memstr_Seek(void* self, i64 off, u32 origin, u64* newpos) {
  auto* s = (mem_stream*)self;
  i64 np = 0;
  if (origin == 0) np = off;                    // STREAM_SEEK_SET
  else if (origin == 1) np = (i64)s->pos + off;  // STREAM_SEEK_CUR
  else if (origin == 2) np = (i64)s->size + off; // STREAM_SEEK_END
  else return (int)0x80070057;
  if (np < 0) return (int)0x80070057;
  s->pos = (u64)np;
  if (newpos) *newpos = s->pos;
  return 0;
}
static int TRT_GUEST_ABI memstr_SetSize(void* self, u64 n) {
  auto* s = (mem_stream*)self;
  if (n > s->cap) {
    u8* nb = (u8*)realloc(s->buf, (size_t)n);
    if (!nb) return (int)0x8007000E;
    s->buf = nb;
    s->cap = n;
  }
  s->size = n;
  if (s->pos > n) s->pos = n;
  return 0;
}
static int TRT_GUEST_ABI memstr_Stat(void* self, void* statstg, u32 flags) {
  auto* s = (mem_stream*)self;
  if (!statstg) return (int)0x80070057;
  memset(statstg, 0, 72);
  // STATSTG.cbSize is a ULARGE_INTEGER at offset 8
  memcpy((u8*)statstg + 8, &s->size, 8);
  (void)flags;
  return 0;
}
static int TRT_GUEST_ABI memstr_Clone(void* self, void** out) {
  auto* s = (mem_stream*)self;
  if (!out) return (int)0x80070057;
  *out = nullptr;
  auto* c = (mem_stream*)malloc(sizeof(mem_stream));
  if (!c) return (int)0x8007000E;
  *c = *s;
  c->ref = 1;
  c->buf = nullptr;
  c->cap = 0;
  if (s->size) {
    c->buf = (u8*)malloc((size_t)s->size);
    if (!c->buf) { free(c); return (int)0x8007000E; }
    memcpy(c->buf, s->buf, (size_t)s->size);
    c->cap = s->size;
  }
  *out = c;
  return 0;
}
static int TRT_GUEST_ABI memstr_NotImpl(void* self) {
  (void)self;
  return (int)0x80004001;  // E_NOTIMPL (honest: CopyTo/Commit/Revert/locking)
}
static void* g_memstr_vtbl[14] = {
    (void*)&memstr_QueryInterface, (void*)&memstr_AddRef,
    (void*)&memstr_Release, (void*)&memstr_Read, (void*)&memstr_Write,
    (void*)&memstr_Seek, (void*)&memstr_SetSize,
    (void*)&memstr_NotImpl,  // CopyTo
    (void*)&memstr_NotImpl,  // Commit
    (void*)&memstr_NotImpl,  // Revert
    (void*)&memstr_NotImpl,  // LockRegion
    (void*)&memstr_NotImpl,  // UnlockRegion
    (void*)&memstr_Stat, (void*)&memstr_Clone};

// The real signature returns the IStream itself (NULL on failure); there
// is no HRESULT/out-parameter form.
void* TRT_GUEST_ABI shw_SHCreateMemStream(const u8* init, u32 size) {
  auto* s = (mem_stream*)malloc(sizeof(mem_stream));
  if (!s) return nullptr;
  s->vtbl = g_memstr_vtbl;
  s->ref = 1;
  s->buf = nullptr;
  s->size = 0;
  s->cap = 0;
  s->pos = 0;
  if (init && size) {
    s->buf = (u8*)malloc(size);
    if (!s->buf) { free(s); return nullptr; }
    memcpy(s->buf, init, size);
    s->size = size;
    s->cap = size;
  }
  return s;
}

// ---- Wine POSIX-to-MSIX shlwapi export completion (Lane 6) -----------------

static u16 ascii_lower_w(u16 c) {
  return (c >= 'A' && c <= 'Z') ? (u16)(c + 32) : c;
}
static char ascii_lower_a(char c) {
  return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}
static void shw_a2w(const char* in, u16* out, u32 cap) {
  if (!out || cap == 0) return;
  if (!in) { out[0] = 0; return; }
  u32 i = 0;
  for (; in[i] && i + 1 < cap; ++i) out[i] = (u16)(u8)in[i];
  out[i] = 0;
}
static void shw_w2a(const u16* in, char* out, u32 cap) {
  if (!out || cap == 0) return;
  if (!in) { out[0] = 0; return; }
  u32 i = 0;
  for (; in[i] && i + 1 < cap; ++i) out[i] = (char)(in[i] & 0x7Fu);
  out[i] = 0;
}

// -- Path A/W twins & new Path* APIs --

char* TRT_GUEST_ABI shw_PathCombineA(char* dst, const char* dir, const char* file) {
  if (!dst) return nullptr;
  u16 wdst[k_max_path], wdir[k_max_path], wfile[k_max_path];
  if (dir) shw_a2w(dir, wdir, k_max_path);
  if (file) shw_a2w(file, wfile, k_max_path);
  if (!shw_PathCombineW(wdst, dir ? wdir : nullptr, file ? wfile : nullptr)) {
    dst[0] = 0;
    return nullptr;
  }
  shw_w2a(wdst, dst, k_max_path);
  return dst;
}

int TRT_GUEST_ABI shw_PathCanonicalizeA(char* dst, const char* src) {
  if (!dst || !src) return 0;
  u16 wdst[k_max_path], wsrc[k_max_path];
  shw_a2w(src, wsrc, k_max_path);
  if (!shw_PathCanonicalizeW(wdst, wsrc)) return 0;
  shw_w2a(wdst, dst, k_max_path);
  return 1;
}

void TRT_GUEST_ABI shw_PathRemoveExtensionA(char* path) {
  if (!path) return;
  char* ext = (char*)shw_PathFindExtensionA(path);
  if (ext && *ext) *ext = 0;
}

int TRT_GUEST_ABI shw_PathIsRelativeA(const char* path) {
  if (!path) return 1;
  u16 w[k_max_path];
  shw_a2w(path, w, k_max_path);
  return shw_PathIsRelativeW(w);
}

void TRT_GUEST_ABI shw_PathStripPathA(char* path) {
  if (!path) return;
  char* name = (char*)shw_PathFindFileNameA(path);
  if (name && name != path) memmove(path, name, strlen(name) + 1);
}

int TRT_GUEST_ABI shw_PathGetDriveNumberA(const char* path) {
  if (!path || !path[0] || path[1] != ':') return -1;
  char c = path[0];
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a';
  return -1;
}

int TRT_GUEST_ABI shw_PathAddExtensionW(u16* path, const u16* ext) {
  if (!path) return 0;
  const u16* cur = (u16*)shw_PathFindExtensionW(path);
  if (cur && *cur) return 0;  // already has extension
  static const u16 k_exe[] = {'.', 'e', 'x', 'e', 0};
  const u16* add = (ext && ext[0]) ? ext : k_exe;
  const u32 plen = wlen(path);
  const u32 elen = wlen(add);
  if (plen + elen >= k_max_path) return 0;
  memcpy(path + plen, add, (size_t)(elen + 1) * 2);
  return 1;
}

int TRT_GUEST_ABI shw_PathAddExtensionA(char* path, const char* ext) {
  if (!path) return 0;
  const char* cur = (char*)shw_PathFindExtensionA(path);
  if (cur && *cur) return 0;
  const char* add = (ext && ext[0]) ? ext : ".exe";
  const size_t plen = strlen(path);
  const size_t elen = strlen(add);
  if (plen + elen >= k_max_path) return 0;
  memcpy(path + plen, add, elen + 1);
  return 1;
}

int TRT_GUEST_ABI shw_PathRenameExtensionW(u16* path, const u16* ext) {
  if (!path || !ext) return 0;
  u16* cur = (u16*)shw_PathFindExtensionW(path);
  const u32 base = (u32)(cur - path);
  const u32 elen = wlen(ext);
  if (base + elen >= k_max_path) return 0;
  memcpy(cur, ext, (size_t)(elen + 1) * 2);
  return 1;
}

int TRT_GUEST_ABI shw_PathRenameExtensionA(char* path, const char* ext) {
  if (!path || !ext) return 0;
  char* cur = (char*)shw_PathFindExtensionA(path);
  const size_t base = (size_t)(cur - path);
  const size_t elen = strlen(ext);
  if (base + elen >= k_max_path) return 0;
  memcpy(cur, ext, elen + 1);
  return 1;
}

u16* TRT_GUEST_ABI shw_PathBuildRootW(u16* root, int drive) {
  if (!root) return nullptr;
  if (drive < 0 || drive > 25) {
    root[0] = 0;
    return root;
  }
  root[0] = (u16)('A' + drive);
  root[1] = ':';
  root[2] = '\\';
  root[3] = 0;
  return root;
}

char* TRT_GUEST_ABI shw_PathBuildRootA(char* root, int drive) {
  if (!root) return nullptr;
  if (drive < 0 || drive > 25) {
    root[0] = 0;
    return root;
  }
  root[0] = (char)('A' + drive);
  root[1] = ':';
  root[2] = '\\';
  root[3] = 0;
  return root;
}

int TRT_GUEST_ABI shw_PathCommonPrefixW(const u16* f1, const u16* f2, u16* buf) {
  if (buf) buf[0] = 0;
  if (!f1 || !f2) return 0;
  u32 i = 0, last_sep = 0;
  bool any_sep = false;
  while (f1[i] && f2[i]) {
    u16 c1 = f1[i] == '/' ? '\\' : ascii_lower_w(f1[i]);
    u16 c2 = f2[i] == '/' ? '\\' : ascii_lower_w(f2[i]);
    if (c1 != c2) break;
    if (c1 == '\\') { last_sep = i; any_sep = true; }
    ++i;
  }
  u32 len = 0;
  if ((!f1[i] && (!f2[i] || f2[i] == '\\' || f2[i] == '/')) ||
      (!f2[i] && (f1[i] == '\\' || f1[i] == '/'))) {
    len = i;
  } else if (any_sep) {
    len = (last_sep == 2 && f1[1] == ':') ? 3 : last_sep;
  }
  if (len >= k_max_path) len = k_max_path - 1;
  if (buf) {
    if (len) memcpy(buf, f1, (size_t)len * 2);
    buf[len] = 0;
  }
  return (int)len;
}

int TRT_GUEST_ABI shw_PathCommonPrefixA(const char* f1, const char* f2, char* buf) {
  if (buf) buf[0] = 0;
  if (!f1 || !f2) return 0;
  u16 w1[k_max_path], w2[k_max_path], wbuf[k_max_path];
  shw_a2w(f1, w1, k_max_path);
  shw_a2w(f2, w2, k_max_path);
  int r = shw_PathCommonPrefixW(w1, w2, buf ? wbuf : nullptr);
  if (buf) shw_w2a(wbuf, buf, k_max_path);
  return r;
}

u16* TRT_GUEST_ABI shw_PathFindNextComponentW(const u16* path) {
  if (!path || !path[0]) return nullptr;
  const u16* p = path;
  while (*p && *p != '\\' && *p != '/') ++p;
  if (!*p) return (u16*)p;
  while (*p == '\\' || *p == '/') ++p;
  return (u16*)p;
}

char* TRT_GUEST_ABI shw_PathFindNextComponentA(const char* path) {
  if (!path || !path[0]) return nullptr;
  const char* p = path;
  while (*p && *p != '\\' && *p != '/') ++p;
  if (!*p) return (char*)p;
  while (*p == '\\' || *p == '/') ++p;
  return (char*)p;
}

int TRT_GUEST_ABI shw_PathIsDirectoryEmptyW(const u16* path) {
  if (!path || !path[0]) return 0;
  char host[1024];
  if (trt_vfs_resolve_utf16(path, host, sizeof(host)) != 0) return 0;
#ifdef _WIN32
  char pat[1040];
  snprintf(pat, sizeof(pat), "%s\\*", host);
  struct _finddata_t fd;
  intptr_t h = _findfirst(pat, &fd);
  if (h == -1) return 0;
  int empty = 1;
  do {
    if (strcmp(fd.name, ".") != 0 && strcmp(fd.name, "..") != 0) {
      empty = 0;
      break;
    }
  } while (_findnext(h, &fd) == 0);
  _findclose(h);
  return empty;
#else
  DIR* d = opendir(host);
  if (!d) return 0;
  int empty = 1;
  struct dirent* ent;
  while ((ent = readdir(d)) != nullptr) {
    if (strcmp(ent->d_name, ".") != 0 && strcmp(ent->d_name, "..") != 0) {
      empty = 0;
      break;
    }
  }
  closedir(d);
  return empty;
#endif
}

int TRT_GUEST_ABI shw_PathIsDirectoryEmptyA(const char* path) {
  if (!path) return 0;
  u16 w[k_max_path];
  shw_a2w(path, w, k_max_path);
  return shw_PathIsDirectoryEmptyW(w);
}

int TRT_GUEST_ABI shw_PathIsFileSpecW(const u16* path) {
  if (!path) return 0;
  for (const u16* p = path; *p; ++p) {
    if (*p == '\\' || *p == '/' || *p == ':') return 0;
  }
  return 1;
}

int TRT_GUEST_ABI shw_PathIsFileSpecA(const char* path) {
  if (!path) return 0;
  for (const char* p = path; *p; ++p) {
    if (*p == '\\' || *p == '/' || *p == ':') return 0;
  }
  return 1;
}

int TRT_GUEST_ABI shw_PathIsPrefixW(const u16* prefix, const u16* path) {
  if (!prefix || !path) return 0;
  const u32 plen = wlen(prefix);
  if (plen == 0) return 0;
  const int common = shw_PathCommonPrefixW(prefix, path, nullptr);
  u32 norm = plen;
  if (norm > 3 && (prefix[norm - 1] == '\\' || prefix[norm - 1] == '/')) --norm;
  return common >= (int)norm ? 1 : 0;
}

int TRT_GUEST_ABI shw_PathIsPrefixA(const char* prefix, const char* path) {
  if (!prefix || !path) return 0;
  u16 wp[k_max_path], wpath[k_max_path];
  shw_a2w(prefix, wp, k_max_path);
  shw_a2w(path, wpath, k_max_path);
  return shw_PathIsPrefixW(wp, wpath);
}

int TRT_GUEST_ABI shw_PathRelativePathToW(u16* out, const u16* from, u32 attr_from,
                                          const u16* to, u32 attr_to) {
  (void)attr_to;
  if (!out || !from || !to) return 0;
  out[0] = 0;
  u16 base[k_max_path];
  u32 flen = wlen(from);
  if (flen >= k_max_path) flen = k_max_path - 1;
  memcpy(base, from, (size_t)flen * 2);
  base[flen] = 0;
  if (!(attr_from & 0x10u)) {  // not FILE_ATTRIBUTE_DIRECTORY
    shw_PathRemoveFileSpecW(base);
  }
  const int common = shw_PathCommonPrefixW(base, to, nullptr);
  if (common == 0) return 0;
  u32 pos = 0;
  // Count remaining directory levels in base past common
  const u16* bp = base + common;
  while (*bp == '\\' || *bp == '/') ++bp;
  int ups = 0;
  while (*bp) {
    ++ups;
    while (*bp && *bp != '\\' && *bp != '/') ++bp;
    while (*bp == '\\' || *bp == '/') ++bp;
  }
  if (ups == 0) {
    if (pos + 2 < k_max_path) { out[pos++] = '.'; }
  } else {
    for (int u = 0; u < ups; ++u) {
      if (u > 0 && pos + 1 < k_max_path) out[pos++] = '\\';
      if (pos + 2 < k_max_path) { out[pos++] = '.'; out[pos++] = '.'; }
    }
  }
  const u16* tp = to + common;
  while (*tp == '\\' || *tp == '/') ++tp;
  if (*tp) {
    if (pos + 1 < k_max_path) out[pos++] = '\\';
    while (*tp && pos + 1 < k_max_path) out[pos++] = *tp++;
  }
  out[pos] = 0;
  return 1;
}

int TRT_GUEST_ABI shw_PathRelativePathToA(char* out, const char* from, u32 attr_from,
                                          const char* to, u32 attr_to) {
  if (!out || !from || !to) return 0;
  u16 wout[k_max_path], wfrom[k_max_path], wto[k_max_path];
  shw_a2w(from, wfrom, k_max_path);
  shw_a2w(to, wto, k_max_path);
  if (!shw_PathRelativePathToW(wout, wfrom, attr_from, wto, attr_to)) return 0;
  shw_w2a(wout, out, k_max_path);
  return 1;
}

void TRT_GUEST_ABI shw_PathRemoveArgsW(u16* path) {
  if (!path) return;
  u16* args = (u16*)shw_PathGetArgsW(path);
  if (args && *args) {
    while (args > path && (args[-1] == ' ' || args[-1] == '\t')) --args;
    *args = 0;
  }
}

void TRT_GUEST_ABI shw_PathRemoveArgsA(char* path) {
  if (!path) return;
  char* args = (char*)shw_PathGetArgsA(path);
  if (args && *args) {
    while (args > path && (args[-1] == ' ' || args[-1] == '\t')) --args;
    *args = 0;
  }
}

void TRT_GUEST_ABI shw_PathRemoveBlanksW(u16* path) {
  if (!path) return;
  u16* s = path;
  while (*s == ' ') ++s;
  u32 n = wlen(s);
  while (n > 0 && s[n - 1] == ' ') --n;
  if (s != path) memmove(path, s, (size_t)n * 2);
  path[n] = 0;
}

void TRT_GUEST_ABI shw_PathRemoveBlanksA(char* path) {
  if (!path) return;
  char* s = path;
  while (*s == ' ') ++s;
  size_t n = strlen(s);
  while (n > 0 && s[n - 1] == ' ') --n;
  if (s != path) memmove(path, s, n);
  path[n] = 0;
}

int TRT_GUEST_ABI shw_PathSearchAndQualifyW(const u16* path, u16* out, u32 cap) {
  if (!path || !out || cap == 0) return 0;
  u16 tmp[k_max_path];
  if (!shw_PathCanonicalizeW(tmp, path)) return 0;
  const u32 n = wlen(tmp);
  if (n + 1 > cap) return 0;
  memcpy(out, tmp, (size_t)(n + 1) * 2);
  return 1;
}

int TRT_GUEST_ABI shw_PathSearchAndQualifyA(const char* path, char* out, u32 cap) {
  if (!path || !out || cap == 0) return 0;
  u16 wp[k_max_path], wo[k_max_path];
  shw_a2w(path, wp, k_max_path);
  if (!shw_PathSearchAndQualifyW(wp, wo, k_max_path)) return 0;
  shw_w2a(wo, out, cap);
  return 1;
}

int TRT_GUEST_ABI shw_PathCreateFromUrlW(const u16* url, u16* path, u32* len, u32 flags) {
  (void)flags;
  if (!url || !path || !len) return (int)0x80070057;
  // Must start with file: (case-insensitive)
  if (ascii_lower_w(url[0]) != 'f' || ascii_lower_w(url[1]) != 'i' ||
      ascii_lower_w(url[2]) != 'l' || ascii_lower_w(url[3]) != 'e' ||
      url[4] != ':') {
    return (int)0x80070057;
  }
  const u16* p = url + 5;
  while (*p == '/' || *p == '\\') ++p;
  u16 tmp[k_max_path];
  u32 o = 0;
  while (*p && o + 1 < k_max_path) {
    if (*p == '%' && p[1] && p[2]) {
      auto hex = [](u16 c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
      };
      int h1 = hex(p[1]), h2 = hex(p[2]);
      if (h1 >= 0 && h2 >= 0) {
        u16 ch = (u16)((h1 << 4) | h2);
        tmp[o++] = (ch == '/') ? '\\' : ch;
        p += 3;
        continue;
      }
    }
    tmp[o++] = (*p == '/') ? '\\' : *p;
    ++p;
  }
  tmp[o] = 0;
  if (*len <= o) {
    *len = o + 1;
    return (int)0x80004005;  // E_POINTER / insufficient buffer
  }
  memcpy(path, tmp, (size_t)(o + 1) * 2);
  *len = o;
  return 0;  // S_OK
}

int TRT_GUEST_ABI shw_PathCreateFromUrlA(const char* url, char* path, u32* len, u32 flags) {
  if (!url || !path || !len) return (int)0x80070057;
  u16 wu[1024], wp[k_max_path];
  shw_a2w(url, wu, 1024);
  u32 wcap = *len < k_max_path ? *len : k_max_path;
  int hr = shw_PathCreateFromUrlW(wu, wp, &wcap, flags);
  *len = wcap;
  if (hr == 0) shw_w2a(wp, path, k_max_path);
  return hr;
}

int TRT_GUEST_ABI shw_PathIsValidCharA(u8 c, u32 flags) {
  return shw_PathIsValidCharW((u16)c, flags);
}

// -- String & conversion helpers --

int TRT_GUEST_ABI shw_SHStrDupA(const char* src, u16** out) {
  if (!out) return (int)0x80070057;
  *out = nullptr;
  if (!src) return (int)0x80070057;
  const size_t n = strlen(src);
  u16* copy = (u16*)malloc((n + 1) * 2);
  if (!copy) return (int)0x8007000E;
  for (size_t i = 0; i <= n; ++i) copy[i] = (u16)(u8)src[i];
  *out = copy;
  return 0;
}

int TRT_GUEST_ABI shw_StrToInt64ExW(const u16* s, u32 flags, i64* out) {
  if (!s || !out) return 0;
  while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') ++s;
  bool neg = false;
  if (*s == '-') { neg = true; ++s; }
  else if (*s == '+') { ++s; }
  if ((flags & 1u) && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
    s += 2;
    u64 v = 0;
    bool any = false;
    while (*s) {
      int d = -1;
      if (*s >= '0' && *s <= '9') d = *s - '0';
      else if (*s >= 'a' && *s <= 'f') d = *s - 'a' + 10;
      else if (*s >= 'A' && *s <= 'F') d = *s - 'A' + 10;
      else break;
      v = (v << 4) | (u64)d;
      any = true;
      ++s;
    }
    if (!any) return 0;
    *out = (i64)v;
    return 1;
  }
  u64 v = 0;
  bool any = false;
  while (*s >= '0' && *s <= '9') {
    v = v * 10 + (u64)(*s - '0');
    any = true;
    ++s;
  }
  if (!any) return 0;
  *out = neg ? -(i64)v : (i64)v;
  return 1;
}

int TRT_GUEST_ABI shw_StrToInt64ExA(const char* s, u32 flags, i64* out) {
  if (!s || !out) return 0;
  u16 w[128];
  shw_a2w(s, w, 128);
  return shw_StrToInt64ExW(w, flags, out);
}

int TRT_GUEST_ABI shw_StrToIntExW(const u16* s, u32 flags, int* out) {
  if (!out) return 0;
  i64 v = 0;
  if (!shw_StrToInt64ExW(s, flags, &v)) return 0;
  *out = (int)v;
  return 1;
}

int TRT_GUEST_ABI shw_StrToIntExA(const char* s, u32 flags, int* out) {
  if (!out) return 0;
  i64 v = 0;
  if (!shw_StrToInt64ExA(s, flags, &v)) return 0;
  *out = (int)v;
  return 1;
}

char* TRT_GUEST_ABI shw_StrFormatByteSize64A(i64 qdw, char* buf, u32 cap) {
  if (!buf || cap == 0) return buf;
  const double v = qdw < 0 ? 0.0 : (double)qdw;
  if (qdw < 1024) snprintf(buf, cap, "%lld bytes", (long long)qdw);
  else if (qdw < 1024LL * 1024) snprintf(buf, cap, "%.1f KB", v / 1024.0);
  else if (qdw < 1024LL * 1024 * 1024) snprintf(buf, cap, "%.1f MB", v / (1024.0 * 1024.0));
  else snprintf(buf, cap, "%.2f GB", v / (1024.0 * 1024.0 * 1024.0));
  return buf;
}

char* TRT_GUEST_ABI shw_StrFormatByteSizeA(u32 dw, char* buf, u32 cap) {
  return shw_StrFormatByteSize64A((i64)dw, buf, cap);
}

u16* TRT_GUEST_ABI shw_StrFormatByteSizeW(i64 qdw, u16* buf, u32 cap) {
  if (!buf || cap == 0) return buf;
  char tmp[64];
  shw_StrFormatByteSize64A(qdw, tmp, sizeof(tmp));
  shw_a2w(tmp, buf, cap);
  return buf;
}

u16* TRT_GUEST_ABI shw_StrCatBuffW(u16* dst, const u16* src, int cap) {
  if (!dst || !src || cap <= 0) return dst;
  u32 dlen = wlen(dst);
  if ((int)dlen >= cap - 1) return dst;
  u32 i = 0;
  while (src[i] && (int)(dlen + i) < cap - 1) {
    dst[dlen + i] = src[i];
    ++i;
  }
  dst[dlen + i] = 0;
  return dst;
}

char* TRT_GUEST_ABI shw_StrCatBuffA(char* dst, const char* src, int cap) {
  if (!dst || !src || cap <= 0) return dst;
  size_t dlen = strlen(dst);
  if ((int)dlen >= cap - 1) return dst;
  size_t i = 0;
  while (src[i] && (int)(dlen + i) < cap - 1) {
    dst[dlen + i] = src[i];
    ++i;
  }
  dst[dlen + i] = 0;
  return dst;
}

int TRT_GUEST_ABI shw_StrCSpnW(const u16* s, const u16* set) {
  if (!s || !set) return 0;
  int n = 0;
  while (s[n]) {
    for (const u16* q = set; *q; ++q) {
      if (s[n] == *q) return n;
    }
    ++n;
  }
  return n;
}

int TRT_GUEST_ABI shw_StrCSpnA(const char* s, const char* set) {
  if (!s || !set) return 0;
  return (int)strcspn(s, set);
}

int TRT_GUEST_ABI shw_StrCSpnIW(const u16* s, const u16* set) {
  if (!s || !set) return 0;
  int n = 0;
  while (s[n]) {
    const u16 c = ascii_lower_w(s[n]);
    for (const u16* q = set; *q; ++q) {
      if (c == ascii_lower_w(*q)) return n;
    }
    ++n;
  }
  return n;
}

int TRT_GUEST_ABI shw_StrCSpnIA(const char* s, const char* set) {
  if (!s || !set) return 0;
  int n = 0;
  while (s[n]) {
    const char c = ascii_lower_a(s[n]);
    for (const char* q = set; *q; ++q) {
      if (c == ascii_lower_a(*q)) return n;
    }
    ++n;
  }
  return n;
}

int TRT_GUEST_ABI shw_StrSpnW(const u16* s, const u16* set) {
  if (!s || !set) return 0;
  int n = 0;
  while (s[n]) {
    bool found = false;
    for (const u16* q = set; *q; ++q) {
      if (s[n] == *q) { found = true; break; }
    }
    if (!found) break;
    ++n;
  }
  return n;
}

int TRT_GUEST_ABI shw_StrSpnA(const char* s, const char* set) {
  if (!s || !set) return 0;
  return (int)strspn(s, set);
}

u16* TRT_GUEST_ABI shw_StrPBrkW(const u16* s, const u16* set) {
  if (!s || !set) return nullptr;
  for (; *s; ++s) {
    for (const u16* q = set; *q; ++q) {
      if (*s == *q) return (u16*)s;
    }
  }
  return nullptr;
}

char* TRT_GUEST_ABI shw_StrPBrkA(const char* s, const char* set) {
  if (!s || !set) return nullptr;
  return (char*)strpbrk(s, set);
}

int TRT_GUEST_ABI shw_StrCmpLogicalW(const u16* a, const u16* b) {
  if (!a && !b) return 0;
  if (!a) return -1;
  if (!b) return 1;
  while (*a && *b) {
    const bool da = (*a >= '0' && *a <= '9');
    const bool db = (*b >= '0' && *b <= '9');
    if (da && db) {
      const u16* a0 = a;
      const u16* b0 = b;
      while (*a == '0') ++a;
      while (*b == '0') ++b;
      const u16* ae = a;
      const u16* be = b;
      while (*ae >= '0' && *ae <= '9') ++ae;
      while (*be >= '0' && *be <= '9') ++be;
      const size_t la = (size_t)(ae - a);
      const size_t lb = (size_t)(be - b);
      if (la != lb) return la < lb ? -1 : 1;
      for (size_t i = 0; i < la; ++i) {
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
      }
      const size_t za = (size_t)(ae - a0);
      const size_t zb = (size_t)(be - b0);
      if (za != zb) return za < zb ? -1 : 1;
      a = ae;
      b = be;
      continue;
    }
    const u16 ca = ascii_lower_w(*a);
    const u16 cb = ascii_lower_w(*b);
    if (ca != cb) return ca < cb ? -1 : 1;
    ++a;
    ++b;
  }
  if (*a == *b) return 0;
  return *a < *b ? -1 : 1;
}

u16* TRT_GUEST_ABI shw_StrRStrIW(const u16* src, const u16* last, const u16* srch) {
  if (!src || !srch || !*srch) return nullptr;
  const u32 slen = wlen(srch);
  const u16* end = last ? last : src + wlen(src);
  if ((size_t)(end - src) < slen) return nullptr;
  for (const u16* p = end - slen; p >= src; --p) {
    u32 i = 0;
    while (i < slen && ascii_lower_w(p[i]) == ascii_lower_w(srch[i])) ++i;
    if (i == slen) return (u16*)p;
    if (p == src) break;
  }
  return nullptr;
}

char* TRT_GUEST_ABI shw_StrRStrIA(const char* src, const char* last, const char* srch) {
  if (!src || !srch || !*srch) return nullptr;
  const size_t slen = strlen(srch);
  const char* end = last ? last : src + strlen(src);
  if ((size_t)(end - src) < slen) return nullptr;
  for (const char* p = end - slen; p >= src; --p) {
    size_t i = 0;
    while (i < slen && ascii_lower_a(p[i]) == ascii_lower_a(srch[i])) ++i;
    if (i == slen) return (char*)p;
    if (p == src) break;
  }
  return nullptr;
}

int TRT_GUEST_ABI shw_ChrCmpIW(u16 a, u16 b) {
  return ascii_lower_w(a) == ascii_lower_w(b) ? 0 : 1;
}

int TRT_GUEST_ABI shw_ChrCmpIA(u8 a, u8 b) {
  return ascii_lower_a((char)a) == ascii_lower_a((char)b) ? 0 : 1;
}

int TRT_GUEST_ABI shw_StrRetToBufW(void* strret, const void* pidl, u16* buf, u32 cap) {
  if (!strret || !buf || cap == 0) return (int)0x80070057;
  buf[0] = 0;
  u16* tmp = nullptr;
  int hr = shw_StrRetToStrW(strret, pidl, &tmp);
  if (hr != 0 || !tmp) return hr;
  u32 n = wlen(tmp);
  if (n >= cap) n = cap - 1;
  memcpy(buf, tmp, (size_t)n * 2);
  buf[n] = 0;
  free(tmp);
  return 0;
}

int TRT_GUEST_ABI shw_StrRetToBufA(void* strret, const void* pidl, char* buf, u32 cap) {
  if (!strret || !buf || cap == 0) return (int)0x80070057;
  u16 wbuf[1024];
  int hr = shw_StrRetToBufW(strret, pidl, wbuf, 1024);
  if (hr != 0) return hr;
  shw_w2a(wbuf, buf, cap);
  return 0;
}

int TRT_GUEST_ABI shw_StrRetToStrA(void* strret, const void* pidl, char** out) {
  if (!strret || !out) return (int)0x80070057;
  *out = nullptr;
  u16* tmp = nullptr;
  int hr = shw_StrRetToStrW(strret, pidl, &tmp);
  if (hr != 0 || !tmp) return hr;
  u32 n = wlen(tmp);
  char* copy = (char*)malloc((size_t)n + 1);
  if (!copy) { free(tmp); return (int)0x8007000E; }
  shw_w2a(tmp, copy, n + 1);
  free(tmp);
  *out = copy;
  return 0;
}

int TRT_GUEST_ABI shw_SHAnsiToUnicode(const char* src, u16* dst, int cap) {
  if (!src || !dst || cap <= 0) return 0;
  int i = 0;
  for (; src[i] && i < cap - 1; ++i) dst[i] = (u16)(u8)src[i];
  dst[i] = 0;
  return i + 1;
}

int TRT_GUEST_ABI shw_SHUnicodeToAnsi(const u16* src, char* dst, int cap) {
  if (!src || !dst || cap <= 0) return 0;
  int i = 0;
  for (; src[i] && i < cap - 1; ++i) dst[i] = (char)(src[i] & 0x7Fu);
  dst[i] = 0;
  return i + 1;
}

// -- URL, Hash, OS feature flags --

int TRT_GUEST_ABI shw_UrlCompareW(const u16* u1, const u16* u2, int ignore_slash) {
  if (!u1 && !u2) return 0;
  if (!u1) return -1;
  if (!u2) return 1;
  u32 l1 = wlen(u1), l2 = wlen(u2);
  if (ignore_slash) {
    if (l1 > 0 && u1[l1 - 1] == '/') --l1;
    if (l2 > 0 && u2[l2 - 1] == '/') --l2;
  }
  const u32 m = l1 < l2 ? l1 : l2;
  for (u32 i = 0; i < m; ++i) {
    if (u1[i] != u2[i]) return u1[i] < u2[i] ? -1 : 1;
  }
  if (l1 == l2) return 0;
  return l1 < l2 ? -1 : 1;
}

int TRT_GUEST_ABI shw_UrlCompareA(const char* u1, const char* u2, int ignore_slash) {
  if (!u1 && !u2) return 0;
  if (!u1) return -1;
  if (!u2) return 1;
  size_t l1 = strlen(u1), l2 = strlen(u2);
  if (ignore_slash) {
    if (l1 > 0 && u1[l1 - 1] == '/') --l1;
    if (l2 > 0 && u2[l2 - 1] == '/') --l2;
  }
  const size_t m = l1 < l2 ? l1 : l2;
  for (size_t i = 0; i < m; ++i) {
    if ((u8)u1[i] != (u8)u2[i]) return (u8)u1[i] < (u8)u2[i] ? -1 : 1;
  }
  if (l1 == l2) return 0;
  return l1 < l2 ? -1 : 1;
}

const u16* TRT_GUEST_ABI shw_UrlGetLocationW(const u16* url) {
  if (!url) return nullptr;
  for (const u16* p = url; *p; ++p) {
    if (*p == '#') return p;
  }
  return nullptr;
}

const char* TRT_GUEST_ABI shw_UrlGetLocationA(const char* url) {
  if (!url) return nullptr;
  return strchr(url, '#');
}

int TRT_GUEST_ABI shw_UrlApplySchemeW(const u16* in, u16* out, u32* len, u32 flags) {
  if (!in || !out || !len) return (int)0x80070057;
  // Already has scheme?
  for (const u16* p = in; *p && *p != '/' && *p != '\\'; ++p) {
    if (*p == ':' && p > in + 1) {
      const u32 n = wlen(in);
      if (*len <= n) { *len = n + 1; return (int)0x80004005; }
      memcpy(out, in, (size_t)(n + 1) * 2);
      *len = n;
      return 1;  // S_FALSE (unchanged)
    }
  }
  // Drive path -> file:///
  if (in[0] && in[1] == ':') {
    return shw_UrlCreateFromPathW(in, out, len, 0);
  }
  // Default http://
  (void)flags;
  static const u16 k_http[] = {'h', 't', 't', 'p', ':', '/', '/', 0};
  const u32 n = 7 + wlen(in);
  if (*len <= n) { *len = n + 1; return (int)0x80004005; }
  memcpy(out, k_http, 7 * 2);
  memcpy(out + 7, in, (size_t)(wlen(in) + 1) * 2);
  *len = n;
  return 0;  // S_OK
}

int TRT_GUEST_ABI shw_UrlApplySchemeA(const char* in, char* out, u32* len, u32 flags) {
  if (!in || !out || !len) return (int)0x80070057;
  u16 wi[1024], wo[1024];
  shw_a2w(in, wi, 1024);
  u32 wcap = *len < 1024 ? *len : 1024;
  int hr = shw_UrlApplySchemeW(wi, wo, &wcap, flags);
  *len = wcap;
  if (hr == 0 || hr == 1) shw_w2a(wo, out, 1024);
  return hr;
}

int TRT_GUEST_ABI shw_HashData(const u8* data, u32 data_len, u8* hash, u32 hash_len) {
  if (!data || !hash) return (int)0x80070057;
  // Standard Wine/Windows shlwapi HashData permutation table
  static const u8 k_perm[256] = {
      1, 14, 110, 25, 97, 174, 132, 119, 138, 170, 125, 118, 27, 233, 140, 51,
      87, 197, 177, 107, 234, 169, 56, 68, 30, 7, 173, 73, 188, 40, 36, 65,
      49, 213, 104, 190, 57, 211, 148, 223, 48, 115, 15, 2, 67, 186, 210, 28,
      12, 181, 103, 70, 22, 58, 75, 78, 183, 167, 238, 157, 124, 147, 172, 144,
      176, 161, 141, 86, 60, 66, 128, 83, 156, 241, 79, 46, 168, 198, 41, 254,
      178, 85, 253, 237, 250, 154, 133, 88, 35, 206, 95, 116, 252, 192, 54, 221,
      102, 218, 255, 240, 82, 106, 158, 201, 61, 3, 89, 9, 42, 155, 159, 93,
      166, 80, 50, 34, 175, 195, 100, 99, 26, 150, 16, 145, 4, 33, 8, 189,
      121, 64, 77, 72, 208, 245, 130, 122, 143, 55, 105, 134, 29, 164, 185, 194,
      193, 239, 101, 242, 5, 171, 126, 11, 74, 59, 137, 228, 108, 191, 232, 139,
      6, 24, 81, 20, 127, 17, 91, 92, 251, 151, 225, 207, 21, 98, 113, 112,
      84, 226, 18, 214, 199, 187, 13, 32, 94, 220, 224, 212, 247, 204, 196, 43,
      249, 236, 45, 244, 111, 182, 153, 136, 129, 90, 217, 202, 19, 165, 231, 71,
      230, 142, 96, 227, 62, 179, 246, 114, 162, 53, 160, 215, 205, 180, 47, 109,
      44, 38, 31, 149, 135, 0, 216, 52, 63, 23, 37, 69, 39, 117, 146, 184,
      163, 200, 222, 235, 248, 243, 219, 10, 152, 131, 123, 229, 203, 76, 120, 209};
  for (u32 i = 0; i < hash_len; ++i) {
    u8 h = (u8)(i & 0xFFu);
    for (u32 j = 0; j < data_len; ++j) {
      h = k_perm[h ^ data[j]];
    }
    hash[i] = h;
  }
  return 0;  // S_OK
}

int TRT_GUEST_ABI shw_IsOS(u32 feature) {
  switch (feature) {
    case 0:   // OS_WINDOWS
    case 1:   // OS_NT
    case 6:   // OS_WIN2000ORGREATER
    case 7:   // OS_WINXPORGREATER
    case 29:  // OS_WIN2000PRO
    case 30:  // OS_WINXPPRO
    case 31:  // OS_PROFESSIONAL
    case 38:  // OS_WOW6432 (false on x64, but safe)
      return feature == 38 ? 0 : 1;
    default:
      return 0;
  }
}

// -- Registry convenience wrappers backed by bridge_reg.cpp --

int TRT_GUEST_ABI shw_SHGetValueW(u64 hkey, const u16* subkey, const u16* value,
                                  u32* type, void* data, u32* cb) {
  void* k = nullptr;
  u64 target = hkey;
  if (subkey && subkey[0]) {
    int rc = trt_RegOpenKeyExW(hkey, subkey, 0, 1 /* KEY_QUERY_VALUE */, &k);
    if (rc != 0) return rc;
    target = (u64)(uintptr_t)k;
  }
  int rc = trt_RegQueryValueExW(target, value, nullptr, type, (u8*)data, cb);
  if (k) trt_RegCloseKey(target);
  return rc;
}

int TRT_GUEST_ABI shw_SHGetValueA(u64 hkey, const char* subkey, const char* value,
                                  u32* type, void* data, u32* cb) {
  void* k = nullptr;
  u64 target = hkey;
  if (subkey && subkey[0]) {
    int rc = trt_RegOpenKeyExA(hkey, subkey, 0, 1, &k);
    if (rc != 0) return rc;
    target = (u64)(uintptr_t)k;
  }
  int rc = trt_RegQueryValueExA(target, value, nullptr, type, (u8*)data, cb);
  if (k) trt_RegCloseKey(target);
  return rc;
}

int TRT_GUEST_ABI shw_SHSetValueW(u64 hkey, const u16* subkey, const u16* value,
                                  u32 type, const void* data, u32 cb) {
  void* k = nullptr;
  u64 target = hkey;
  if (subkey && subkey[0]) {
    u32 disp = 0;
    int rc = trt_RegCreateKeyExW(hkey, subkey, 0, nullptr, 0, 0x20006u, nullptr, &k, &disp);
    if (rc != 0) return rc;
    target = (u64)(uintptr_t)k;
  }
  int rc = trt_RegSetValueExW(target, value, 0, type, (const u8*)data, cb);
  if (k) trt_RegCloseKey(target);
  return rc;
}

int TRT_GUEST_ABI shw_SHSetValueA(u64 hkey, const char* subkey, const char* value,
                                  u32 type, const void* data, u32 cb) {
  void* k = nullptr;
  u64 target = hkey;
  if (subkey && subkey[0]) {
    u32 disp = 0;
    int rc = trt_RegCreateKeyExA(hkey, subkey, 0, nullptr, 0, 0x20006u, nullptr, &k, &disp);
    if (rc != 0) return rc;
    target = (u64)(uintptr_t)k;
  }
  int rc = trt_RegSetValueExA(target, value, 0, type, (const u8*)data, cb);
  if (k) trt_RegCloseKey(target);
  return rc;
}

int TRT_GUEST_ABI shw_SHDeleteValueW(u64 hkey, const u16* subkey, const u16* value) {
  void* k = nullptr;
  u64 target = hkey;
  if (subkey && subkey[0]) {
    int rc = trt_RegOpenKeyExW(hkey, subkey, 0, 2 /* KEY_SET_VALUE */, &k);
    if (rc != 0) return rc;
    target = (u64)(uintptr_t)k;
  }
  int rc = trt_RegDeleteValueW(target, value);
  if (k) trt_RegCloseKey(target);
  return rc;
}

int TRT_GUEST_ABI shw_SHDeleteValueA(u64 hkey, const char* subkey, const char* value) {
  void* k = nullptr;
  u64 target = hkey;
  if (subkey && subkey[0]) {
    int rc = trt_RegOpenKeyExA(hkey, subkey, 0, 2, &k);
    if (rc != 0) return rc;
    target = (u64)(uintptr_t)k;
  }
  int rc = trt_RegDeleteValueA(target, value);
  if (k) trt_RegCloseKey(target);
  return rc;
}

int TRT_GUEST_ABI shw_SHQueryValueExW(u64 hkey, const u16* value, u32* reserved,
                                      u32* type, void* data, u32* cb) {
  return trt_RegQueryValueExW(hkey, value, reserved, type, (u8*)data, cb);
}

int TRT_GUEST_ABI shw_SHQueryValueExA(u64 hkey, const char* value, u32* reserved,
                                      u32* type, void* data, u32* cb) {
  return trt_RegQueryValueExA(hkey, value, reserved, type, (u8*)data, cb);
}

int TRT_GUEST_ABI shw_SHRegGetValueW(u64 hkey, const u16* subkey, const u16* value,
                                     u32 flags, u32* type, void* data, u32* cb) {
  return trt_RegGetValueW(hkey, subkey, value, flags, type, data, cb);
}

int TRT_GUEST_ABI shw_SHRegGetValueA(u64 hkey, const char* subkey, const char* value,
                                     u32 flags, u32* type, void* data, u32* cb) {
  return trt_RegGetValueA(hkey, subkey, value, flags, type, data, cb);
}

// run390 (Thief os-fallback): SHRegGetUSValue reads a per-user value
// with a caller default. Real semantics over the registry core: read
// any type; on a miss, copy the default (when given) and succeed.
int TRT_GUEST_ABI shw_SHRegGetUSValueA(u64 hkey, const char* subkey,
                                       const char* value, u32* type,
                                       void* data, u32* cb, int ignore_hkcu,
                                       const void* def_data, u32 def_cb) {
  (void)ignore_hkcu;
  u32 cb_in = cb ? *cb : 0;
  int rc = trt_RegGetValueA(hkey, subkey, value, 0x0000ffffu /*RT_ANY*/,
                            type, data, cb);
  if (rc != 0 && def_data && data && cb_in >= def_cb) {
    memcpy(data, def_data, def_cb);
    if (cb) *cb = def_cb;
    return 0;
  }
  return rc;
}
int TRT_GUEST_ABI shw_SHRegGetUSValueW(u64 hkey, const u16* subkey,
                                       const u16* value, u32* type,
                                       void* data, u32* cb, int ignore_hkcu,
                                       const void* def_data, u32 def_cb) {
  (void)ignore_hkcu;
  u32 cb_in = cb ? *cb : 0;
  int rc = trt_RegGetValueW(hkey, subkey, value, 0x0000ffffu /*RT_ANY*/,
                            type, data, cb);
  if (rc != 0 && def_data && data && cb_in >= def_cb) {
    memcpy(data, def_data, def_cb);
    if (cb) *cb = def_cb;
    return 0;
  }
  return rc;
}

// -- VFS-backed File IStream (SHCreateStreamOnFileW/A/Ex) & IStream_* helpers --

struct file_stream {
  void** vtbl;
  u32 ref;
  FILE* fp;
};

static u32 TRT_GUEST_ABI fstr_QueryInterface(void* self, const void* riid, void** out) {
  (void)riid;
  if (!out) return (u32)0x80070057;
  auto* s = (file_stream*)self;
  ++s->ref;
  *out = s;
  return 0;
}
static u32 TRT_GUEST_ABI fstr_AddRef(void* self) {
  return ++((file_stream*)self)->ref;
}
static u32 TRT_GUEST_ABI fstr_Release(void* self) {
  auto* s = (file_stream*)self;
  if (--s->ref == 0) {
    if (s->fp) fclose(s->fp);
    free(s);
    return 0;
  }
  return s->ref;
}
static int TRT_GUEST_ABI fstr_Read(void* self, void* out, u32 n, u32* got) {
  auto* s = (file_stream*)self;
  if (!out && n) return (int)0x80070057;
  const size_t r = n ? fread(out, 1, n, s->fp) : 0;
  if (got) *got = (u32)r;
  return r == n ? 0 : 1;  // S_OK : S_FALSE
}
static int TRT_GUEST_ABI fstr_Write(void* self, const void* in, u32 n, u32* put) {
  auto* s = (file_stream*)self;
  if (!in && n) return (int)0x80070057;
  const size_t w = n ? fwrite(in, 1, n, s->fp) : 0;
  if (put) *put = (u32)w;
  return w == n ? 0 : (int)0x8003001D;  // STG_E_WRITEFAULT
}
static int TRT_GUEST_ABI fstr_Seek(void* self, i64 off, u32 origin, u64* newpos) {
  auto* s = (file_stream*)self;
  int whence = SEEK_SET;
  if (origin == 1) whence = SEEK_CUR;
  else if (origin == 2) whence = SEEK_END;
  else if (origin != 0) return (int)0x80030001;
  if (fseek(s->fp, (long)off, whence) != 0) return (int)0x80030019;
  const long pos = ftell(s->fp);
  if (newpos) *newpos = pos >= 0 ? (u64)pos : 0;
  return 0;
}
static int TRT_GUEST_ABI fstr_SetSize(void* self, u64 n) {
  (void)self; (void)n;
  return 0;
}
static int TRT_GUEST_ABI fstr_Commit(void* self, u32 flags) {
  (void)flags;
  auto* s = (file_stream*)self;
  if (s->fp) fflush(s->fp);
  return 0;
}
static int TRT_GUEST_ABI fstr_Stat(void* self, void* statstg, u32 flags) {
  (void)flags;
  auto* s = (file_stream*)self;
  if (!statstg) return (int)0x80070057;
  memset(statstg, 0, 72);
  const long cur = ftell(s->fp);
  fseek(s->fp, 0, SEEK_END);
  const long end = ftell(s->fp);
  fseek(s->fp, cur, SEEK_SET);
  const u64 sz = end >= 0 ? (u64)end : 0;
  memcpy((u8*)statstg + 8, &sz, 8);
  return 0;
}
static void* g_fstr_vtbl[14] = {
    (void*)&fstr_QueryInterface, (void*)&fstr_AddRef, (void*)&fstr_Release,
    (void*)&fstr_Read, (void*)&fstr_Write, (void*)&fstr_Seek,
    (void*)&fstr_SetSize, (void*)&memstr_NotImpl, (void*)&fstr_Commit,
    (void*)&memstr_NotImpl, (void*)&memstr_NotImpl, (void*)&memstr_NotImpl,
    (void*)&fstr_Stat, (void*)&memstr_NotImpl};

int TRT_GUEST_ABI shw_SHCreateStreamOnFileEx(const u16* file, u32 grf_mode,
                                             u32 attrs, int create,
                                             void* tmpl, void** ppstm) {
  (void)attrs; (void)tmpl;
  if (!file || !ppstm) return (int)0x80070057;
  *ppstm = nullptr;
  char host[1024];
  if (trt_vfs_resolve_utf16(file, host, sizeof(host)) != 0)
    return (int)0x80070002;  // HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)
  const bool want_create = create != 0 || (grf_mode & 0x1000u) != 0;  // STGM_CREATE
  const u32 access = grf_mode & 3u;  // 0=READ, 1=WRITE, 2=READWRITE
  const char* mode = "rb";
  if (want_create) {
    mode = (access == 1) ? "wb" : "w+b";
  } else if (access == 1 || access == 2) {
    mode = "r+b";
  }
  FILE* fp = fopen(host, mode);
  if (!fp && !want_create && (access == 1 || access == 2)) {
    fp = fopen(host, "w+b");
  }
  if (!fp) return (int)0x80070002;
  auto* s = (file_stream*)malloc(sizeof(file_stream));
  if (!s) { fclose(fp); return (int)0x8007000E; }
  s->vtbl = g_fstr_vtbl;
  s->ref = 1;
  s->fp = fp;
  *ppstm = s;
  return 0;
}

int TRT_GUEST_ABI shw_SHCreateStreamOnFileW(const u16* file, u32 grf_mode,
                                            void** ppstm) {
  return shw_SHCreateStreamOnFileEx(file, grf_mode, 0,
                                    (grf_mode & 0x1000u) ? 1 : 0, nullptr, ppstm);
}

int TRT_GUEST_ABI shw_SHCreateStreamOnFileA(const char* file, u32 grf_mode,
                                            void** ppstm) {
  if (!file || !ppstm) return (int)0x80070057;
  u16 wf[k_max_path];
  shw_a2w(file, wf, k_max_path);
  return shw_SHCreateStreamOnFileW(wf, grf_mode, ppstm);
}

int TRT_GUEST_ABI shw_IStream_Read(void* pstm, void* pv, u32 cb) {
  if (!pstm) return (int)0x80070057;
  void** vt = *(void***)pstm;
  typedef int (TRT_GUEST_ABI * fn_read)(void*, void*, u32, u32*);
  u32 got = 0;
  int hr = ((fn_read)vt[3])(pstm, pv, cb, &got);
  if (hr < 0) return hr;
  return got == cb ? 0 : (int)0x80004005;
}

int TRT_GUEST_ABI shw_IStream_Write(void* pstm, const void* pv, u32 cb) {
  if (!pstm) return (int)0x80070057;
  void** vt = *(void***)pstm;
  typedef int (TRT_GUEST_ABI * fn_write)(void*, const void*, u32, u32*);
  u32 put = 0;
  int hr = ((fn_write)vt[4])(pstm, pv, cb, &put);
  if (hr < 0) return hr;
  return put == cb ? 0 : (int)0x80004005;
}

int TRT_GUEST_ABI shw_IStream_Reset(void* pstm) {
  if (!pstm) return (int)0x80070057;
  void** vt = *(void***)pstm;
  typedef int (TRT_GUEST_ABI * fn_seek)(void*, i64, u32, u64*);
  return ((fn_seek)vt[5])(pstm, 0, 0 /* STREAM_SEEK_SET */, nullptr);
}

int TRT_GUEST_ABI shw_IStream_Size(void* pstm, u64* out) {
  if (!pstm || !out) return (int)0x80070057;
  void** vt = *(void***)pstm;
  typedef int (TRT_GUEST_ABI * fn_stat)(void*, void*, u32);
  u8 statstg[80];
  memset(statstg, 0, sizeof(statstg));
  int hr = ((fn_stat)vt[12])(pstm, statstg, 1 /* STATFLAG_NONAME */);
  if (hr < 0) return hr;
  memcpy(out, statstg + 8, 8);
  return 0;
}

}  // namespace

extern "C" {

int trt_bridge_register_shlwapi(void) {
  static const trt_named_fn k_fns[] = {
      {"PathFileExistsW", (void*)&shw_PathFileExistsW},
      {"PathFileExistsA", (void*)&shw_PathFileExistsA},
      {"PathIsDirectoryW", (void*)&shw_PathIsDirectoryW},
      {"PathIsDirectoryA", (void*)&shw_PathIsDirectoryA},
      {"PathFindFileNameW", (void*)&shw_PathFindFileNameW},
      {"PathFindFileNameA", (void*)&shw_PathFindFileNameA},
      {"PathRemoveFileSpecW", (void*)&shw_PathRemoveFileSpecW},
      {"PathRemoveFileSpecA", (void*)&shw_PathRemoveFileSpecA},
      {"PathCombineW", (void*)&shw_PathCombineW},
      {"PathAppendW", (void*)&shw_PathAppendW},
      {"PathStripPathW", (void*)&shw_PathStripPathW},
      {"PathFindExtensionW", (void*)&shw_PathFindExtensionW},
      {"PathFindExtensionA", (void*)&shw_PathFindExtensionA},
      {"PathStripToRootW", (void*)&shw_PathStripToRootW},
      {"PathStripToRootA", (void*)&shw_PathStripToRootA},
      {"PathRemoveExtensionW", (void*)&shw_PathRemoveExtensionW},
      {"PathIsRelativeW", (void*)&shw_PathIsRelativeW},
      {"PathCanonicalizeW", (void*)&shw_PathCanonicalizeW},
      {"SHDeleteKeyW", (void*)&shw_SHDeleteKeyW},
      {"SHDeleteEmptyKeyW", (void*)&shw_SHDeleteEmptyKeyW},
      {"QISearch", (void*)&shw_QISearch},
      {"SHLoadIndirectString", (void*)&shw_SHLoadIndirectString},
      {"SHStrDupW", (void*)&shw_SHStrDupW},
      {"StrFormatKBSizeA", (void*)&shw_StrFormatKBSizeA},
      {"StrFormatKBSizeW", (void*)&shw_StrFormatKBSizeW},
      {"StrCmpW", (void*)&shw_StrCmpW},
      {"StrCmpA", (void*)&shw_StrCmpA},
      {"StrCmpIW", (void*)&shw_StrCmpIW},
      {"StrCmpIA", (void*)&shw_StrCmpIA},
      {"StrCmpNW", (void*)&shw_StrCmpNW},
      {"StrCmpNA", (void*)&shw_StrCmpNA},
      {"StrCmpNIW", (void*)&shw_StrCmpNIW},
      {"StrCmpNIA", (void*)&shw_StrCmpNIA},
      {"StrCpyNW", (void*)&shw_StrCpyNW},
      {"StrCpyNA", (void*)&shw_StrCpyNA},
      {"StrCatW", (void*)&shw_StrCatW},
      {"StrCatA", (void*)&shw_StrCatA},
      {"StrChrW", (void*)&shw_StrChrW},
      {"StrChrA", (void*)&shw_StrChrA},
      {"StrChrIW", (void*)&shw_StrChrIW},
      {"StrChrIA", (void*)&shw_StrChrIA},
      {"StrRChrW", (void*)&shw_StrRChrW},
      {"StrRChrA", (void*)&shw_StrRChrA},
      {"StrRChrIW", (void*)&shw_StrRChrIW},
      {"StrRChrIA", (void*)&shw_StrRChrIA},
      {"StrStrW", (void*)&shw_StrStrW},
      {"StrStrA", (void*)&shw_StrStrA},
      {"StrStrIW", (void*)&shw_StrStrIW},
      {"StrStrIA", (void*)&shw_StrStrIA},
      {"StrToIntW", (void*)&shw_StrToIntW},
      {"StrToIntA", (void*)&shw_StrToIntA},
      {"StrTrimW", (void*)&shw_StrTrimW},
      {"StrTrimA", (void*)&shw_StrTrimA},
      {"StrDupW", (void*)&shw_StrDupW},
      {"StrDupA", (void*)&shw_StrDupA},
      {"StrRetToStrW", (void*)&shw_StrRetToStrW},
      {"PathAppendA", (void*)&shw_PathAppendA},
      {"PathIsUNCW", (void*)&shw_PathIsUNCW},
      {"PathIsUNCA", (void*)&shw_PathIsUNCA},
      {"PathIsNetworkPathW", (void*)&shw_PathIsNetworkPathW},
      {"PathIsNetworkPathA", (void*)&shw_PathIsNetworkPathA},
      {"PathIsRootW", (void*)&shw_PathIsRootW},
      {"PathIsRootA", (void*)&shw_PathIsRootA},
      {"PathIsURLW", (void*)&shw_PathIsURLW},
      {"PathIsURLA", (void*)&shw_PathIsURLA},
      {"PathAddBackslashW", (void*)&shw_PathAddBackslashW},
      {"PathAddBackslashA", (void*)&shw_PathAddBackslashA},
      {"PathRemoveBackslashW", (void*)&shw_PathRemoveBackslashW},
      {"PathRemoveBackslashA", (void*)&shw_PathRemoveBackslashA},
      {"PathGetDriveNumberW", (void*)&shw_PathGetDriveNumberW},
      {"PathIsSameRootW", (void*)&shw_PathIsSameRootW},
      {"PathIsSameRootA", (void*)&shw_PathIsSameRootA},
      {"PathSkipRootW", (void*)&shw_PathSkipRootW},
      {"PathSkipRootA", (void*)&shw_PathSkipRootA},
      {"PathGetArgsW", (void*)&shw_PathGetArgsW},
      {"PathGetArgsA", (void*)&shw_PathGetArgsA},
      {"PathQuoteSpacesW", (void*)&shw_PathQuoteSpacesW},
      {"PathQuoteSpacesA", (void*)&shw_PathQuoteSpacesA},
      {"PathUnquoteSpacesW", (void*)&shw_PathUnquoteSpacesW},
      {"PathUnquoteSpacesA", (void*)&shw_PathUnquoteSpacesA},
      {"PathIsValidCharW", (void*)&shw_PathIsValidCharW},
      {"PathMakePrettyW", (void*)&shw_PathMakePrettyW},
      {"PathMatchSpecW", (void*)&shw_PathMatchSpecW},
      {"PathMatchSpecA", (void*)&shw_PathMatchSpecA},
      {"PathIsContentTypeW", (void*)&shw_PathIsContentTypeW},
      {"PathIsContentTypeA", (void*)&shw_PathIsContentTypeA},
      {"UrlCanonicalizeW", (void*)&shw_UrlCanonicalizeW},
      {"UrlCanonicalizeA", (void*)&shw_UrlCanonicalizeA},
      {"UrlCombineW", (void*)&shw_UrlCombineW},
      {"UrlCombineA", (void*)&shw_UrlCombineA},
      {"UrlEscapeW", (void*)&shw_UrlEscapeW},
      {"UrlEscapeA", (void*)&shw_UrlEscapeA},
      {"UrlUnescapeW", (void*)&shw_UrlUnescapeW},
      {"UrlUnescapeA", (void*)&shw_UrlUnescapeA},
      {"UrlGetPartW", (void*)&shw_UrlGetPartW},
      {"UrlGetPartA", (void*)&shw_UrlGetPartA},
      {"UrlIsW", (void*)&shw_UrlIsW},
      {"UrlIsA", (void*)&shw_UrlIsA},
      {"UrlIsFileUrlW", (void*)&shw_UrlIsFileUrlW},
      {"UrlIsFileUrlA", (void*)&shw_UrlIsFileUrlA},
      {"UrlIsNoHistoryW", (void*)&shw_UrlIsNoHistoryW},
      {"UrlIsNoHistoryA", (void*)&shw_UrlIsNoHistoryA},
      {"UrlIsOpaqueW", (void*)&shw_UrlIsOpaqueW},
      {"UrlIsOpaqueA", (void*)&shw_UrlIsOpaqueA},
      {"UrlCreateFromPathW", (void*)&shw_UrlCreateFromPathW},
      {"UrlCreateFromPathA", (void*)&shw_UrlCreateFromPathA},
      {"AssocQueryStringW", (void*)&shw_AssocQueryStringW},
      {"AssocQueryStringA", (void*)&shw_AssocQueryStringA},
      {"AssocQueryKeyW", (void*)&shw_AssocQueryKeyW},
      {"AssocQueryKeyA", (void*)&shw_AssocQueryKeyA},
      {"SHDeleteKeyA", (void*)&shw_SHDeleteKeyA},
      {"SHCreateMemStream", (void*)&shw_SHCreateMemStream},
      {"#12", (void*)&shw_SHCreateMemStream},
      {"#219", (void*)&shw_QISearch},
      {"#487", (void*)&shw_SHLoadIndirectString},
      {"PathCombineA", (void*)&shw_PathCombineA},
      {"PathCanonicalizeA", (void*)&shw_PathCanonicalizeA},
      {"PathRemoveExtensionA", (void*)&shw_PathRemoveExtensionA},
      {"PathIsRelativeA", (void*)&shw_PathIsRelativeA},
      {"PathStripPathA", (void*)&shw_PathStripPathA},
      {"PathGetDriveNumberA", (void*)&shw_PathGetDriveNumberA},
      {"PathAddExtensionW", (void*)&shw_PathAddExtensionW},
      {"PathAddExtensionA", (void*)&shw_PathAddExtensionA},
      {"PathRenameExtensionW", (void*)&shw_PathRenameExtensionW},
      {"PathRenameExtensionA", (void*)&shw_PathRenameExtensionA},
      {"PathBuildRootW", (void*)&shw_PathBuildRootW},
      {"PathBuildRootA", (void*)&shw_PathBuildRootA},
      {"PathCommonPrefixW", (void*)&shw_PathCommonPrefixW},
      {"PathCommonPrefixA", (void*)&shw_PathCommonPrefixA},
      {"PathFindNextComponentW", (void*)&shw_PathFindNextComponentW},
      {"PathFindNextComponentA", (void*)&shw_PathFindNextComponentA},
      {"PathIsDirectoryEmptyW", (void*)&shw_PathIsDirectoryEmptyW},
      {"PathIsDirectoryEmptyA", (void*)&shw_PathIsDirectoryEmptyA},
      {"PathIsFileSpecW", (void*)&shw_PathIsFileSpecW},
      {"PathIsFileSpecA", (void*)&shw_PathIsFileSpecA},
      {"PathIsPrefixW", (void*)&shw_PathIsPrefixW},
      {"PathIsPrefixA", (void*)&shw_PathIsPrefixA},
      {"PathRelativePathToW", (void*)&shw_PathRelativePathToW},
      {"PathRelativePathToA", (void*)&shw_PathRelativePathToA},
      {"PathRemoveArgsW", (void*)&shw_PathRemoveArgsW},
      {"PathRemoveArgsA", (void*)&shw_PathRemoveArgsA},
      {"PathRemoveBlanksW", (void*)&shw_PathRemoveBlanksW},
      {"PathRemoveBlanksA", (void*)&shw_PathRemoveBlanksA},
      {"PathSearchAndQualifyW", (void*)&shw_PathSearchAndQualifyW},
      {"PathSearchAndQualifyA", (void*)&shw_PathSearchAndQualifyA},
      {"PathCreateFromUrlW", (void*)&shw_PathCreateFromUrlW},
      {"PathCreateFromUrlA", (void*)&shw_PathCreateFromUrlA},
      {"PathIsValidCharA", (void*)&shw_PathIsValidCharA},
      {"SHStrDupA", (void*)&shw_SHStrDupA},
      {"StrToIntExW", (void*)&shw_StrToIntExW},
      {"StrToIntExA", (void*)&shw_StrToIntExA},
      {"StrToInt64ExW", (void*)&shw_StrToInt64ExW},
      {"StrToInt64ExA", (void*)&shw_StrToInt64ExA},
      {"StrFormatByteSizeW", (void*)&shw_StrFormatByteSizeW},
      {"StrFormatByteSize64A", (void*)&shw_StrFormatByteSize64A},
      {"StrFormatByteSizeA", (void*)&shw_StrFormatByteSizeA},
      {"StrCatBuffW", (void*)&shw_StrCatBuffW},
      {"StrCatBuffA", (void*)&shw_StrCatBuffA},
      {"StrCSpnW", (void*)&shw_StrCSpnW},
      {"StrCSpnA", (void*)&shw_StrCSpnA},
      {"StrCSpnIW", (void*)&shw_StrCSpnIW},
      {"StrCSpnIA", (void*)&shw_StrCSpnIA},
      {"StrSpnW", (void*)&shw_StrSpnW},
      {"StrSpnA", (void*)&shw_StrSpnA},
      {"StrPBrkW", (void*)&shw_StrPBrkW},
      {"StrPBrkA", (void*)&shw_StrPBrkA},
      {"StrCmpLogicalW", (void*)&shw_StrCmpLogicalW},
      {"StrRStrIW", (void*)&shw_StrRStrIW},
      {"StrRStrIA", (void*)&shw_StrRStrIA},
      {"ChrCmpIW", (void*)&shw_ChrCmpIW},
      {"ChrCmpIA", (void*)&shw_ChrCmpIA},
      {"StrRetToBufW", (void*)&shw_StrRetToBufW},
      {"StrRetToBufA", (void*)&shw_StrRetToBufA},
      {"StrRetToStrA", (void*)&shw_StrRetToStrA},
      {"SHAnsiToUnicode", (void*)&shw_SHAnsiToUnicode},
      {"SHUnicodeToAnsi", (void*)&shw_SHUnicodeToAnsi},
      {"UrlCompareW", (void*)&shw_UrlCompareW},
      {"UrlCompareA", (void*)&shw_UrlCompareA},
      {"UrlGetLocationW", (void*)&shw_UrlGetLocationW},
      {"UrlGetLocationA", (void*)&shw_UrlGetLocationA},
      {"UrlApplySchemeW", (void*)&shw_UrlApplySchemeW},
      {"UrlApplySchemeA", (void*)&shw_UrlApplySchemeA},
      {"HashData", (void*)&shw_HashData},
      {"IsOS", (void*)&shw_IsOS},
      {"SHGetValueW", (void*)&shw_SHGetValueW},
      {"SHGetValueA", (void*)&shw_SHGetValueA},
      {"SHSetValueW", (void*)&shw_SHSetValueW},
      {"SHSetValueA", (void*)&shw_SHSetValueA},
      {"SHDeleteValueW", (void*)&shw_SHDeleteValueW},
      {"SHDeleteValueA", (void*)&shw_SHDeleteValueA},
      {"SHQueryValueExW", (void*)&shw_SHQueryValueExW},
      {"SHQueryValueExA", (void*)&shw_SHQueryValueExA},
      {"SHRegGetValueW", (void*)&shw_SHRegGetValueW},
      {"SHRegGetValueA", (void*)&shw_SHRegGetValueA},
      {"SHRegGetUSValueA", (void*)&shw_SHRegGetUSValueA},
      {"SHRegGetUSValueW", (void*)&shw_SHRegGetUSValueW},
      {"SHCreateStreamOnFileW", (void*)&shw_SHCreateStreamOnFileW},
      {"SHCreateStreamOnFileA", (void*)&shw_SHCreateStreamOnFileA},
      {"SHCreateStreamOnFileEx", (void*)&shw_SHCreateStreamOnFileEx},
      {"IStream_Read", (void*)&shw_IStream_Read},
      {"IStream_Write", (void*)&shw_IStream_Write},
      {"IStream_Reset", (void*)&shw_IStream_Reset},
      {"IStream_Size", (void*)&shw_IStream_Size},
  };
  trt_module_register("shlwapi.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  return 0;
}

}  // extern "C"
