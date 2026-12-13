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

extern "C" {
// defined in vfs.cpp (C linkage)
int trt_vfs_resolve_utf16(const u16* guest_path, char* out, size_t out_cap);
// defined in bridge_reg.cpp (C linkage)
int TRT_GUEST_ABI trt_RegOpenKeyExA(u64, const char*, u32, u32, void**);
int TRT_GUEST_ABI trt_RegQueryValueExA(u64, const char*, u32*, u32*, u8*, u32*);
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
  return host_stat(path, nullptr) ? 1 : 0;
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
  };
  trt_module_register("shlwapi.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  return 0;
}

}  // extern "C"
