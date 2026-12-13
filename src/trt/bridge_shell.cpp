// tiramisu/src/trt/bridge_shell.cpp
// Shell32 bridge. See bridge_shell.h.
//
// Folder mapping (guest C:\ is LocalState\drive_c):
//   CSIDL_PROFILE            -> C:\users\player
//   CSIDL_MYDOCUMENTS        -> C:\users\player\Documents
//   CSIDL_LOCAL_APPDATA      -> C:\users\player\AppData\Local
//   CSIDL_ROAMING_APPDATA    -> C:\users\player\AppData\Roaming
//   CSIDL_COMMON_APPDATA     -> C:\ProgramData
//   CSIDL_PERSONAL == MYDOCUMENTS; CSIDL_PROGRAM_FILES -> C:\Program Files
//   (trans-audit D-07: 0x0026 was wrongly mapped to AppData\Local\Low).
//   The rest fail visibly with the csidl in the log.
//
// SHGetKnownFolderPath maps the FOLDERID_* GUIDs games actually pass
// (Documents {FDD39AD0..}, LocalAppData {F1B32785..}, Profile {5E6C858F..},
// Roaming AppData {3EB685DB..}, ProgramData {62AB5D82..}).
//
// Both wide and ANSI entry points fill a MAX_PATH (260) buffer; the VFS
// mkdirs the folder when the SHF_FLAG_CREATE bit (0x8000) is set.
#include "bridge_shell.h"
#include "bridge_user32.h"
#include "pe.h"
#include "thunk.h"
#include "trt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>
#ifdef _WIN32
#include <direct.h>  // _mkdir
#include <sys/stat.h>  // struct _stat (shfi_stat)
#else
#include <sys/stat.h>
#include <sys/types.h>
#include <errno.h>
#endif

namespace shellhelpers {
inline int mk_dir(const char* p) {
#ifdef _WIN32
  return _mkdir(p);
#else
  return mkdir(p, 0755);
#endif
}
}

extern "C" {
// defined in vfs.cpp (C linkage)
int trt_vfs_resolve_utf16(const u16* guest_path, char* out, size_t out_cap);
int TRT_GUEST_ABI trt_RegOpenKeyExA(u64, const char*, u32, u32, void**);
int TRT_GUEST_ABI trt_RegQueryValueExA(u64, const char*, u32*, u32*, u8*, u32*);
int TRT_GUEST_ABI trt_RegCloseKey(u64);
}

// unique name, file scope, OUTSIDE extern "C" (the log collision rule)
namespace shelllog {
static void line(const char* s) { trt_core_log(s); }
}
#define log_line(s_) shelllog::line(s_)

namespace {

constexpr int S_OK_ = 0;
constexpr int E_FAIL_ = (int)0x80004005;
constexpr int E_INVALIDARG_ = (int)0x80070057;
[[maybe_unused]] constexpr int E_HANDLE_ = (int)0x80070006;
constexpr u32 k_max_path = 260;
constexpr u32 CSIDL_FLAG_CREATE = 0x8000;

// Forward: defined in the PIDL section below; SHGetPathFromIDListW/A use it.
int pidl_to_path(const void* pidl, char* out, u32 cap);

void TRT_STDCALL shell_SHGetSettings(u32* flags, u32 mask) {
  if (!flags || (mask & 0xFFABu) == 0) return;
  constexpr const char* advanced =
      "Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced";
  void* key = nullptr;
  trt_RegOpenKeyExA(0x80000001u, advanced, 0, 1, &key); // HKCU, KEY_QUERY_VALUE

  // SSF_* request flags and SHELLFLAGSTATE bit offsets differ.
  struct option {
    u32 mask;
    u8 bit;
    const char* value_name;
    u32 enabled_value;
    bool default_enabled;
  };
  constexpr option options[] = {
      {0x0001, 0,  "Hidden",          1, false},
      {0x0002, 1,  "HideFileExt",     0, false},
      {0x8000, 2,  "ConfirmFileDelete", 0, true},
      {0x0020, 3,  "ShowSuperHidden", 1, false},
      {0x0008, 4,  "ShowCompColor",   1, false},
      {0x0080, 5,  nullptr,           0, true},
      {0x0200, 6,  nullptr,           0, false},
      {0x0400, 7,  nullptr,           0, false},
      {0x0800, 8,  "DontPrettyPath",  1, false},
      {0x0100, 9,  "ShowAttribCol",   1, false},
      {0x1000, 10, "MapNetDrvBtn",    1, false},
      {0x2000, 11, "ShowInfoTip",     1, true},
      {0x4000, 12, "HideIcons",       1, false},
  };
  for (const auto& o : options) {
    if (!(mask & o.mask)) continue;
    bool enabled = o.default_enabled;
    if (key && o.value_name) {
      u32 value = 0, type = 0, bytes = sizeof(value);
      if (trt_RegQueryValueExA((uintptr_t)key, o.value_name, nullptr, &type,
                              (u8*)&value, &bytes) == 0 && type == 4 && bytes == sizeof(value)) {
        enabled = value == o.enabled_value;
      }
    }
    const u32 state_mask = 1u << o.bit;
    *flags = (*flags & ~state_mask) | (enabled ? state_mask : 0);
  }
  if (key) trt_RegCloseKey((uintptr_t)key);
}

// csidl -> vfs path (utf8). Returns 0 = known, 1 = unsupported (named).
int csidl_path(u32 csidl, char* out, u32 cap) {
  u32 base = csidl & ~CSIDL_FLAG_CREATE;
  switch (base) {
    case 0x0028:  // CSIDL_PROFILE
      snprintf(out, cap, "C:\\users\\player");
      break;
    case 0x0005:  // CSIDL_PERSONAL / CSIDL_MYDOCUMENTS
      snprintf(out, cap, "C:\\users\\player\\Documents");
      break;
    case 0x001C:  // CSIDL_LOCAL_APPDATA
      snprintf(out, cap, "C:\\users\\player\\AppData\\Local");
      break;
    case 0x001A:  // CSIDL_ROAMING_APPDATA
      snprintf(out, cap, "C:\\users\\player\\AppData\\Roaming");
      break;
    case 0x0023:  // CSIDL_COMMON_APPDATA
      snprintf(out, cap, "C:\\ProgramData");
      break;
    case 0x0026:  // CSIDL_PROGRAM_FILES (trans-audit D-07: was LocalLow)
      snprintf(out, cap, "C:\\Program Files");
      break;
    case 0x002A:  // CSIDL_PROGRAM_FILESX86
      snprintf(out, cap, "C:\\Program Files (x86)");
      break;
    case 0x0024:  // CSIDL_WINDOWS
      snprintf(out, cap, "C:\\Windows");
      break;
    case 0x0025:  // CSIDL_SYSTEM
      snprintf(out, cap, "C:\\Windows\\System32");
      break;
    case 0x0014:  // CSIDL_FONTS
      snprintf(out, cap, "C:\\Windows\\Fonts");
      break;
    case 0x000B:  // CSIDL_STARTMENU
      snprintf(out, cap, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu");
      break;
    case 0x0002:  // CSIDL_PROGRAMS
      snprintf(out, cap, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs");
      break;
    case 0x0007:  // CSIDL_STARTUP
      snprintf(out, cap, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs\\Startup");
      break;
    case 0x000D:  // CSIDL_MYMUSIC
      snprintf(out, cap, "C:\\users\\player\\Music");
      break;
    case 0x000E:  // CSIDL_MYVIDEO
      snprintf(out, cap, "C:\\users\\player\\Videos");
      break;
    case 0x0000:  // CSIDL_DESKTOP
      snprintf(out, cap, "C:\\users\\player\\Desktop");
      break;
    case 0x0015:  // CSIDL_TEMPLATES
      snprintf(out, cap, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Templates");
      break;
    case 0x0008:  // CSIDL_RECENT
      snprintf(out, cap, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Recent");
      break;
    case 0x0009:  // CSIDL_SENDTO
      snprintf(out, cap, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\SendTo");
      break;
    case 0x002E:  // CSIDL_COMMON_DOCUMENTS
      snprintf(out, cap, "C:\\Users\\Public\\Documents");
      break;
    case 0x0021:  // CSIDL_COMMON_FAVORITES
      snprintf(out, cap, "C:\\Users\\Public\\Favorites");
      break;
    case 0x001D:  // CSIDL_COMMON_PICTURES
      snprintf(out, cap, "C:\\Users\\Public\\Pictures");
      break;
    case 0x001E:  // CSIDL_COMMON_MUSIC
      snprintf(out, cap, "C:\\Users\\Public\\Music");
      break;
    case 0x001F:  // CSIDL_COMMON_VIDEO
      snprintf(out, cap, "C:\\Users\\Public\\Videos");
      break;
    case 0x0020:  // CSIDL_DESKTOPDIRECTORY
      snprintf(out, cap, "C:\\users\\player\\Desktop");
      break;
    case 0x0027:  // CSIDL_MYPICTURES
      snprintf(out, cap, "C:\\users\\player\\Pictures");
      break;
    default:
      return 1;
  }
  return 0;
}

// mkdir through the VFS so the game can write its save immediately
void ensure_dir(const char* vfs_path) {
  // resolve through the VFS to the host path, mkdir each component
  u16 wide[k_max_path];
  u32 n = 0;
  for (; vfs_path[n] && n < k_max_path - 1; ++n)
    wide[n] = (u16)(u8)vfs_path[n];
  wide[n] = 0;
  char host[1024];
  if (trt_vfs_resolve_utf16(wide, host, sizeof(host)) != 0) return;
  for (char* p = host + 1; *p; ++p) {
    if (*p == '/' || *p == '\\') {
      const char saved = *p;
      *p = 0;
      shellhelpers::mk_dir(host);  // EEXIST is fine
      *p = saved;
    }
  }
  shellhelpers::mk_dir(host);
}

void utf8_to_utf16(const char* in, u16* out, u32 cap) {
  u32 o = 0;
  for (u32 i = 0; in[i] && o + 1 < cap; ++i) out[o++] = (u16)(u8)in[i];
  out[o] = 0;
}

int TRT_GUEST_ABI shell_SHGetFolderPathW(void* hwnd, u32 csidl, void* token,
                                         u32 flags, u16* path_out) {
  (void)hwnd; (void)token;
  if (!path_out) return E_INVALIDARG_;
  char p8[k_max_path];
  if (csidl_path(csidl, p8, sizeof(p8)) != 0) {
    char line[128];
    snprintf(line, sizeof(line),
             "shell: SHGetFolderPathW csidl=0x%x -> E_FAIL (no mapping)", csidl);
    log_line(line);
    return E_FAIL_;
  }
  // Standard Windows profile directories always exist on a real machine;
  // materialize them on C: so games probing AppData\Roaming never walk past root.
  const bool flag_create = ((csidl | flags) & CSIDL_FLAG_CREATE) != 0;
  ensure_dir(p8);
  utf8_to_utf16(p8, path_out, k_max_path);
  char line[160];
  snprintf(line, sizeof(line), "shell: SHGetFolderPathW csidl=0x%x -> %s%s",
           csidl, p8, flag_create ? " (created)" : "");
  log_line(line);
  return S_OK_;
}

int TRT_GUEST_ABI shell_SHGetFolderPathA(void* /*hwnd*/, u32 csidl, void* /*token*/,
                                         u32 flags, char* path_out) {
  if (!path_out) return E_INVALIDARG_;
  if (csidl_path(csidl, path_out, k_max_path) != 0) {
    char line[128];
    snprintf(line, sizeof(line),
             "shell: SHGetFolderPathA csidl=0x%x -> E_FAIL (no mapping)", csidl);
    log_line(line);
    return E_FAIL_;
  }
  (void)flags;
  ensure_dir(path_out);
  char line[160];
  snprintf(line, sizeof(line), "shell: SHGetFolderPathA csidl=0x%x -> %s",
           csidl, path_out);
  log_line(line);
  return S_OK_;
}

// ---- FOLDERID GUIDs (first 8 bytes identify; games use these five) ----
struct guid8 { u32 a; u16 b, c; };
int knownfolder_path(const u8* g, char* out, u32 cap) {
  const guid8* id = (const guid8*)g;
  struct { u32 a; u16 b, c; const char* path; } table[] = {
      // FOLDERID_Documents {FDD39AD0-238F-46AF-ADB4-6C85480369C7}
      {0xFDD39AD0u, 0x238F, 0x46AF, "C:\\users\\player\\Documents"},
      // FOLDERID_LocalAppData {F1B32785-6FBA-4FCF-9D55-7B8E7F157091}
      {0xF1B32785u, 0x6FBA, 0x4FCF, "C:\\users\\player\\AppData\\Local"},
      // FOLDERID_Profile {5E6C858F-0E22-4760-9AFE-EA3317B67173}
      {0x5E6C858Fu, 0x0E22, 0x4760, "C:\\users\\player"},
      // FOLDERID_RoamingAppData {3EB685DB-65F9-4CF6-A03A-E3EF65729F3D}
      {0x3EB685DBu, 0x65F9, 0x4CF6, "C:\\users\\player\\AppData\\Roaming"},
      // FOLDERID_ProgramData {62AB5D82-FDC1-4DC3-9A70-5B0E9E5C6EB4}
      {0x62AB5D82u, 0xFDC1, 0x4DC3, "C:\\ProgramData"},
      // FOLDERID_SavedGames {4C5C32FA-BB47-4C5C-B1A7-17439CE19972}
      {0x4C5C32FAu, 0xBB47, 0x4C5C, "C:\\users\\player\\Saved Games"},
      // FOLDERID_LocalAppDataLow {A520A1A4-1780-4FF6-BD18-167343C5AF16}
      // (Unity Application.persistentDataPath)
      {0xA520A1A4u, 0x1780, 0x4FF6, "C:\\users\\player\\AppData\\LocalLow"},
      // FOLDERID_Desktop {B4BFCC3A-DB2C-424C-B029-7FE99A87C641}
      {0xB4BFCC3Au, 0xDB2C, 0x424C, "C:\\users\\player\\Desktop"},
      // FOLDERID_Pictures {33E28130-4E1E-4676-835A-98395C3BC3BB}
      {0x33E28130u, 0x4E1E, 0x4676, "C:\\users\\player\\Pictures"},
      // FOLDERID_Music {4BD8D571-6D19-48D3-BE97-422220080E43}
      {0x4BD8D571u, 0x6D19, 0x48D3, "C:\\users\\player\\Music"},
      // FOLDERID_Videos {18989B1D-99B5-455B-841C-AB7C74E4DDFC}
      {0x18989B1Du, 0x99B5, 0x455B, "C:\\users\\player\\Videos"},
      // FOLDERID_Downloads {374DE290-123F-4565-9164-39C4925E467B}
      {0x374DE290u, 0x123F, 0x4565, "C:\\users\\player\\Downloads"},
      // FOLDERID_Public {DFDF76A2-C82A-4D63-906A-5644AC457385}
      {0xDFDF76A2u, 0xC82A, 0x4D63, "C:\\Users\\Public"},
      // FOLDERID_ProgramFiles {905E63B6-C1BF-494E-B29C-65B732D3D21A}
      {0x905E63B6u, 0xC1BF, 0x494E, "C:\\Program Files"},
      // FOLDERID_ProgramFilesX86 {7C5A40EF-A0FB-4BFC-874A-C0F2E0B9FA1E}
      {0x7C5A40EFu, 0xA0FB, 0x4BFC, "C:\\Program Files (x86)"},
      // FOLDERID_Windows {F38BF404-1D43-42F2-9305-67DE0B28FC23}
      {0xF38BF404u, 0x1D43, 0x42F2, "C:\\Windows"},
      // FOLDERID_System {1AC14E77-02E7-4E5D-B744-2EB1AE5198B7}
      {0x1AC14E77u, 0x02E7, 0x4E5D, "C:\\Windows\\System32"},
      // FOLDERID_Fonts {FD228CB7-AE11-4AE3-864C-16F3910AB8FE}
      {0xFD228CB7u, 0xAE11, 0x4AE3, "C:\\Windows\\Fonts"},
  };
  for (u32 i = 0; i < sizeof(table) / sizeof(table[0]); ++i) {
    if (id->a == table[i].a && id->b == table[i].b && id->c == table[i].c) {
      snprintf(out, cap, "%s", table[i].path);
      return 0;
    }
  }
  return 1;
}

int TRT_GUEST_ABI shell_SHGetKnownFolderPath(const u8* rfid, u32 flags,
                                             void* token, u16** path_out) {
  (void)flags; (void)token;
  if (!path_out) return E_INVALIDARG_;
  *path_out = nullptr;
  if (!rfid) return E_INVALIDARG_;
  char p8[k_max_path];
  if (knownfolder_path(rfid, p8, sizeof(p8)) != 0) {
    char guid[40];
    // print the first field for the log
    char line[128];
    guid8 id;
    memcpy(&id, rfid, sizeof(id));
    snprintf(guid, sizeof(guid), "{%08X-%04X-%04X-...}", id.a, id.b, id.c);
    snprintf(line, sizeof(line),
             "shell: SHGetKnownFolderPath %s -> E_FAIL (no mapping)",
             guid);
    log_line(line);
    { char st_line[160]; snprintf(st_line, sizeof(st_line), "strtrace: SHGetKnownFolderPath -> guid=%s path=NULL (E_FAIL)", guid); log_line(st_line); }
    return E_FAIL_;
  }
  ensure_dir(p8);
  const u32 len = (u32)strlen(p8);
  u16* buf = (u16*)malloc(((size_t)len + 1) * sizeof(u16));
  if (!buf) return (int)0x8007000Eu;  // E_OUTOFMEMORY
  utf8_to_utf16(p8, buf, len + 1);
  *path_out = buf;
  char line[160];
  snprintf(line, sizeof(line), "shell: SHGetKnownFolderPath -> %s", p8);
  log_line(line);
  { char st_line[256]; snprintf(st_line, sizeof(st_line), "strtrace: SHGetKnownFolderPath -> path_out=%p buf=%p value=\"%.128s\"", (void*)path_out, (void*)buf, p8); log_line(st_line); }
  return S_OK_;
}

// ---- SHGetMalloc: an IMalloc that is the CRT heap ----
// The SDK-exact IMalloc vtable: Alloc=3, Realloc=4, Free=5, GetSize=6,
// DidAlloc=7, HeapMinimize=8 (IUnknown 0..2).
struct malloc_vt {
  void* fns[9];
};

u32 TRT_GUEST_ABI im_QueryInterface(void*, const void*, void**) { return (u32)E_FAIL_; }
u32 TRT_GUEST_ABI im_AddRef(void*) { return 2; }
u32 TRT_GUEST_ABI im_Release(void*) { return 1; }
void* TRT_GUEST_ABI im_Alloc(void*, u32 bytes) { return bytes ? malloc(bytes) : nullptr; }
void* TRT_GUEST_ABI im_Realloc(void*, void* p, u32 bytes) { return realloc(p, bytes); }
void TRT_GUEST_ABI im_Free(void*, void* p) { free(p); }
u32 TRT_GUEST_ABI im_GetSize(void*, void*) { return 0; }
i32 TRT_GUEST_ABI im_DidAlloc(void*, void*) { return -1; }  // maybe
void TRT_GUEST_ABI im_HeapMinimize(void*) {}

malloc_vt g_malloc_vt = {
    (void*)&im_QueryInterface, (void*)&im_AddRef, (void*)&im_Release,
    (void*)&im_Alloc,          (void*)&im_Realloc, (void*)&im_Free,
    (void*)&im_GetSize,        (void*)&im_DidAlloc, (void*)&im_HeapMinimize};
void* g_malloc_obj = &g_malloc_vt;  // the object's [0] is its vtable pointer

int TRT_GUEST_ABI shell_SHGetMalloc(void** out) {
  if (!out) return E_INVALIDARG_;
  *out = &g_malloc_obj;
  return S_OK_;
}

// ---- ShellExecute: no shell on console; fail visibly and name the verb ----
int TRT_GUEST_ABI shell_ShellExecuteExW(void* info) {
  char line[128];
  snprintf(line, sizeof(line),
           "shell: ShellExecuteExW -> 0 (no shell on console; %s)",
           info ? "info struct present" : "null info");
  log_line(line);
  return 0;  // FALSE: the caller checks and falls back
}

int TRT_GUEST_ABI shell_ShellExecuteExA(void* info) {
  return shell_ShellExecuteExW(info);
}

void* TRT_GUEST_ABI shell_ShellExecuteW(void* hwnd, const u16* verb,
                                        const u16* /*file*/, const u16* args,
                                        const u16* dir, int show) {
  (void)hwnd; (void)show; (void)dir; (void)args;
  char verb8[32] = "?";
  if (verb) {
    u32 i = 0;
    for (; verb[i] && i < sizeof(verb8) - 1; ++i) verb8[i] = (char)verb[i];
    verb8[i] = 0;
  }
  char line[128];
  snprintf(line, sizeof(line),
           "shell: ShellExecuteW verb=%s -> 2 (SE_ERR_NOASSOC: no shell)",
           verb8);
  log_line(line);
  return (void*)(uintptr_t)2;  // SE_ERR_NOASSOC, a named failure
}

void* TRT_GUEST_ABI shell_ShellExecuteA(void* hwnd, const char* verb,
                                        const char* /*file*/, const char* args,
                                        const char* dir, int show) {
  (void)hwnd; (void)show; (void)dir; (void)args;
  char line[128];
  snprintf(line, sizeof(line),
           "shell: ShellExecuteA verb=%s -> 2 (SE_ERR_NOASSOC: no shell)",
           verb ? verb : "?");
  log_line(line);
  return (void*)(uintptr_t)2;  // SE_ERR_NOASSOC, a named failure
}

// ---- ILFree/ILCreateFromPath come in pairs; no shell item parsing here ----
void TRT_GUEST_ABI shell_ILFree(void* pidl) { free(pidl); }

// ---- SHCreateDirectoryExW (UnityCrashHandler): create a directory path ----
// Real semantics: creates nested dirs, returns ERROR_ALREADY_EXISTS (183)
// when the leaf already exists, ERROR_SUCCESS (0) on creation.
int TRT_GUEST_ABI shell_SHCreateDirectoryExW(void* hwnd, const u16* path,
                                             void* attr) {
  (void)hwnd; (void)attr;
  char host[1024];
  if (!path || trt_vfs_resolve_utf16(path, host, sizeof(host)) != 0) {
    char line[128];
    snprintf(line, sizeof(line), "shell: SHCreateDirectoryExW -> path unresolvable");
    log_line(line);
    return (int)0x8007000B;  // E_INVALIDARG-shaped: named failure
  }
  char line[224];
  // SHCreateDirectoryEx creates the whole chain, not just the leaf.
  for (char* p = host + 1; *p; ++p) {
    if ((*p == '/' || *p == '\\') && p[1]) {
      const char saved = *p;
      *p = 0;
      shellhelpers::mk_dir(host);  // EEXIST is fine; leaf reports real errors
      *p = saved;
    }
  }
  const int rc = shellhelpers::mk_dir(host);
  if (rc == 0) {
    snprintf(line, sizeof(line), "shell: SHCreateDirectoryExW %s -> created", host);
    log_line(line);
    return 0;
  }
  if (errno == EEXIST) {
    snprintf(line, sizeof(line),
             "shell: SHCreateDirectoryExW %s -> ERROR_ALREADY_EXISTS", host);
    log_line(line);
    return 183;
  }
  snprintf(line, sizeof(line),
           "shell: SHCreateDirectoryExW %s -> mkdir failed (errno=%d)", host, errno);
  log_line(line);
  return (int)0x80070005;  // E_ACCESSDENIED-shaped: named failure
}

// ---- CommandLineToArgvW (UnityPlayer + crash handler): standard argv split
// Real semantics: returns pointer to [argv0..argvN, NULL] in one buffer;
// *lpNumArgs gets the count. Program name is argv0.
u16** TRT_GUEST_ABI shell_CommandLineToArgvW(const u16* cmdline, i32* count) {
  if (!count) return nullptr;
  *count = 0;
  if (!cmdline) return nullptr;  // real ole32 faults; we fail named
  // tokenize honoring quotes
  static u16* argv_buf[64];
  static u16 storage[64][512];
  static u16* tail[2] = {nullptr, nullptr};
  u32 nargs = 0;
  u32 i = 0;
  while (cmdline[i] && nargs < 64) {
    while (cmdline[i] == ' ' || cmdline[i] == '\t') ++i;
    if (!cmdline[i]) break;
    u32 j = 0;
    bool in_quotes = false;
    while (cmdline[i] && (in_quotes || (cmdline[i] != ' ' && cmdline[i] != '\t'))) {
      if (cmdline[i] == '"') { in_quotes = !in_quotes; ++i; continue; }
      if (j < 512 - 1) storage[nargs][j++] = cmdline[i];
      ++i;
    }
    storage[nargs][j] = 0;
    argv_buf[nargs] = storage[nargs];
    ++nargs;
  }
  tail[0] = nullptr;
  argv_buf[nargs] = nullptr;
  *count = (i32)nargs;
  char line[128];
  snprintf(line, sizeof(line), "shell: CommandLineToArgvW -> %u args", nargs);
  log_line(line);
  return argv_buf;
}

// ---- SHFileOperationW (UnityPlayer): file copy/move/delete/rename.
// v0: no shell file ops — fail VISIBLY with the op code named so the work
// item is in the log, never silently pretend success.
int TRT_GUEST_ABI shell_SHFileOperationW(void* /*op*/) {
  char line[128];
  snprintf(line, sizeof(line),
           "shell: SHFileOperationW -> 0xDE7A (named: no shell file ops yet)");
  log_line(line);
  return 0xDE7A;
}

void TRT_GUEST_ABI shell_DragAcceptFiles(void* hwnd, int accept) {
  (void)hwnd; (void)accept;
}

void TRT_GUEST_ABI shell_DragFinish(void* hdrop) {
  // DragQueryFileW hands back synthetic records (no GlobalAlloc backing), so
  // there is nothing to GlobalFree — the real contract (release the HDROP)
  // is met vacuously. Logged so a future real-HDROP implementation revisits.
  char line[128];
  snprintf(line, sizeof(line), "shell: DragFinish(%p) -> released (synthetic)",
           hdrop);
  log_line(line);
}

u32 TRT_GUEST_ABI shell_DragQueryFileW(void* hdrop, u32 idx, u16* buf, u32 cch) {
  (void)hdrop; (void)idx;
  if (buf && cch > 0) buf[0] = 0;
  return 0;
}

void* TRT_GUEST_ABI shell_SHBrowseForFolderW(const void* /*browse_info*/) {
  // No shell folder browser on the console. NULL = the user cancelled the
  // dialog (real semantics); the caller falls back to typed path entry.
  char line[128];
  snprintf(line, sizeof(line),
           "shell: SHBrowseForFolderW -> NULL (no folder picker on console; "
           "caller falls back to manual entry)");
  log_line(line);
  return nullptr;
}

void* TRT_GUEST_ABI shell_SHBrowseForFolderA(const void* browse_info) {
  return shell_SHBrowseForFolderW(browse_info);
}

int TRT_GUEST_ABI shell_SHGetPathFromIDListW(const void* pidl, u16* path) {
  if (!path) return 0;
  path[0] = 0;
  char p8[k_max_path];
  if (pidl_to_path(pidl, p8, sizeof(p8)) != 0) return 0;
  utf8_to_utf16(p8, path, k_max_path);
  return 1;
}

int TRT_GUEST_ABI shell_SHGetPathFromIDListA(const void* pidl, char* path) {
  if (!path) return 0;
  path[0] = 0;
  char p8[k_max_path];
  if (pidl_to_path(pidl, p8, sizeof(p8)) != 0) return 0;
  snprintf(path, k_max_path, "%s", p8);
  return 1;
}

int TRT_GUEST_ABI shell_SHCreateItemFromParsingName(const u16* path, void* pbc,
                                                   const void* riid,
                                                   void** ppv) {
  (void)path; (void)pbc; (void)riid;
  if (ppv) *ppv = nullptr;
  return (int)0x80004001u;  // E_NOTIMPL (fail-visible)
}

int TRT_GUEST_ABI shell_SHGetPropertyStoreForWindow(void* hwnd,
                                                    const void* riid,
                                                    void** ppv) {
  (void)hwnd; (void)riid;
  if (ppv) *ppv = nullptr;
  return (int)0x80004001u;
}

int TRT_GUEST_ABI shell_SetCurrentProcessExplicitAppUserModelID(const u16* id) {
  (void)id;
  return 0;  // S_OK (AppContainer AppUserModelID is host-assigned)
}

int TRT_GUEST_ABI shell_Shell_NotifyIconGetRect(const void* nid, void* rect) {
  (void)nid;
  if (rect) memset(rect, 0, 16);
  return (int)0x80004005u;  // E_FAIL: no tray icon surface on Xbox
}

int TRT_GUEST_ABI shell_Shell_NotifyIconW(u32 msg, void* nid) {
  (void)msg; (void)nid;
  return 0;  // FALSE: no system tray on console UWP
}

// ---- PE .rsrc icon extraction --------------------------------------------
struct shell_pe_sec {
  u32 va, vsize, raw_size, raw_ptr;
};

static u16 sh_rd16(const u8* p) { u16 v; memcpy(&v, p, 2); return v; }
static u32 sh_rd32(const u8* p) { u32 v; memcpy(&v, p, 4); return v; }

static size_t sh_rva_to_off(const std::vector<shell_pe_sec>& secs, u32 rva, size_t total) {
  for (const auto& s : secs) {
    const u32 span = s.vsize ? s.vsize : s.raw_size;
    if (span && rva >= s.va && rva - s.va < span) {
      const size_t off = (size_t)s.raw_ptr + (size_t)(rva - s.va);
      if (off < total) return off;
    }
  }
  return (size_t)-1;
}

static bool sh_resolve_open_path(const char* raw_path, char* out, size_t out_cap) {
  if (!raw_path || !raw_path[0]) return false;
  if (raw_path[1] == ':' && (raw_path[2] == '\\' || raw_path[2] == '/')) {
    u16 w[512];
    size_t i = 0;
    for (; raw_path[i] && i + 1 < 512; ++i) w[i] = (u16)(u8)raw_path[i];
    w[i] = 0;
    if (trt_vfs_resolve_utf16(w, out, out_cap) == 0) return true;
  }
  snprintf(out, out_cap, "%s", raw_path);
  return true;
}

struct pe_icon_dim { int w; int h; };

static std::vector<pe_icon_dim> scan_pe_group_icons(const char* path) {
  std::vector<pe_icon_dim> out;
  char host[1024];
  if (!sh_resolve_open_path(path, host, sizeof(host))) return out;
  FILE* f = fopen(host, "rb");
  if (!f) return out;
  fseek(f, 0, SEEK_END);
  long fsz = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (fsz <= 128 || fsz > 64 * 1024 * 1024) {
    fclose(f);
    return out;
  }
  std::vector<u8> buf((size_t)fsz);
  size_t got = fread(buf.data(), 1, (size_t)fsz, f);
  fclose(f);
  const u8* d = buf.data();
  const size_t total = got;
  if (total < sizeof(trt_dos_header)) return out;
  trt_dos_header dos{};
  memcpy(&dos, d, sizeof(dos));
  if (dos.e_magic != 0x5A4D) return out;
  const size_t nt = dos.e_lfanew;
  if (nt + 4 + sizeof(trt_file_header) + 2 > total) return out;
  if (sh_rd32(d + nt) != 0x00004550u) return out;
  trt_file_header fh{};
  memcpy(&fh, d + nt + 4, sizeof(fh));
  const size_t opt_off = nt + 4 + sizeof(fh);
  const u16 magic = sh_rd16(d + opt_off);
  const bool pe32 = (magic == TRT_PE_OPT32_MAGIC);
  const bool pe64 = (magic == 0x020b);
  if (!pe32 && !pe64) return out;
  const size_t dirs_off = opt_off + (pe32 ? TRT_PE32_OPT_DIRS_OFF : TRT_PE64_OPT_DIRS_OFF);
  if (dirs_off + sizeof(trt_data_directory) * TRT_PE_NUM_DIRECTORIES > total) return out;
  trt_data_directory dirs[TRT_PE_NUM_DIRECTORIES];
  memcpy(dirs, d + dirs_off, sizeof(dirs));
  const u32 rsrc_rva = dirs[2 /*IMAGE_DIRECTORY_ENTRY_RESOURCE*/].virtual_address;
  const u32 rsrc_sz = dirs[2].size;
  if (!rsrc_rva || !rsrc_sz) return out;

  std::vector<shell_pe_sec> secs;
  const size_t sec_off = opt_off + fh.size_of_optional_header;
  for (u16 i = 0; i < fh.number_of_sections; ++i) {
    const size_t o = sec_off + (size_t)i * sizeof(trt_section_header);
    if (o + sizeof(trt_section_header) > total) break;
    trt_section_header sh{};
    memcpy(&sh, d + o, sizeof(sh));
    secs.push_back({sh.virtual_address, sh.virtual_size,
                    sh.size_of_raw_data, sh.pointer_to_raw_data});
  }
  const size_t rsrc_base = sh_rva_to_off(secs, rsrc_rva, total);
  if (rsrc_base == (size_t)-1 || rsrc_base + 16 > total) return out;

  const u16 t_named = sh_rd16(d + rsrc_base + 12);
  const u16 t_ided = sh_rd16(d + rsrc_base + 14);
  const u32 t_cnt = (u32)(t_named + t_ided);
  for (u32 ti = 0; ti < t_cnt; ++ti) {
    const size_t eo = rsrc_base + 16 + (size_t)ti * 8;
    if (eo + 8 > total) break;
    const u32 id = sh_rd32(d + eo);
    const u32 val = sh_rd32(d + eo + 4);
    if ((id & 0x80000000u) == 0 && (id & 0xFFFFu) == 14u /*RT_GROUP_ICON*/ &&
        (val & 0x80000000u) != 0) {
      const size_t gdir = rsrc_base + (size_t)(val & 0x7FFFFFFFu);
      if (gdir + 16 > total) break;
      const u32 gcnt = (u32)sh_rd16(d + gdir + 12) + sh_rd16(d + gdir + 14);
      for (u32 gi = 0; gi < gcnt; ++gi) {
        const size_t geo = gdir + 16 + (size_t)gi * 8;
        if (geo + 8 > total) break;
        const u32 gval = sh_rd32(d + geo + 4);
        int iw = 32, ih = 32;
        if (gval & 0x80000000u) {
          const size_t ldir = rsrc_base + (size_t)(gval & 0x7FFFFFFFu);
          if (ldir + 24 <= total) {
            const u32 lcnt = (u32)sh_rd16(d + ldir + 12) + sh_rd16(d + ldir + 14);
            if (lcnt > 0) {
              const u32 dval = sh_rd32(d + ldir + 16 + 4);
              if ((dval & 0x80000000u) == 0) {
                const size_t de = rsrc_base + (size_t)dval;
                if (de + 16 <= total) {
                  const u32 data_off = (u32)sh_rva_to_off(secs, sh_rd32(d + de), total);
                  const u32 data_sz = sh_rd32(d + de + 4);
                  if (data_off != (u32)-1 && (size_t)data_off + 20 <= total && data_sz >= 20) {
                    const u16 grp_cnt = sh_rd16(d + data_off + 4);
                    if (grp_cnt > 0) {
                      const u8 w0 = d[data_off + 6];
                      const u8 h0 = d[data_off + 7];
                      iw = w0 ? (int)w0 : 256;
                      ih = h0 ? (int)h0 : 256;
                    }
                  }
                }
              }
            }
          }
        }
        out.push_back({iw, ih});
      }
      break;
    }
  }
  return out;
}

u32 extract_icons_common(const char* path, int index, void** large,
                         void** small, u32 count) {
  if (large && count > 0) memset(large, 0, count * sizeof(void*));
  if (small && count > 0) memset(small, 0, count * sizeof(void*));
  const std::vector<pe_icon_dim> icons = scan_pe_group_icons(path);
  if (index == -1) return (u32)icons.size();
  if (index < 0 || (size_t)index >= icons.size() || count == 0 || (!large && !small))
    return 0;
  u32 extracted = 0;
  for (u32 i = 0; i < count && (size_t)index + i < icons.size(); ++i) {
    const auto& dim = icons[(size_t)index + i];
    if (large) large[i] = trt_user32_icon_alloc(dim.w, dim.h);
    if (small) small[i] = trt_user32_icon_alloc(16, 16);
    ++extracted;
  }
  return extracted;
}

u32 TRT_GUEST_ABI shell_ExtractIconExW(const u16* file, int index, void** large,
                                       void** small, u32 count) {
  char nm[512] = "";
  if (file && trt_utf16_to_utf8(file, nm, sizeof(nm)) != 0) nm[0] = 0;
  const u32 got = extract_icons_common(nm, index, large, small, count);
  char line[256];
  snprintf(line, sizeof(line),
           "shell32: ExtractIconExW(\"%s\", index=%d, n=%u) -> %u icon(s)",
           nm, index, count, got);
  log_line(line);
  return got;
}

u32 TRT_GUEST_ABI shell_ExtractIconExA(const char* file, int index, void** large,
                                       void** small, u32 count) {
  const u32 got = extract_icons_common(file ? file : "", index, large, small, count);
  char line[256];
  snprintf(line, sizeof(line),
           "shell32: ExtractIconExA(\"%s\", index=%d, n=%u) -> %u icon(s)",
           file ? file : "", index, count, got);
  log_line(line);
  return got;
}

void* TRT_GUEST_ABI shell_ExtractIconW(void* inst, const u16* file, u32 index) {
  (void)inst;
  char nm[512] = "";
  if (file && trt_utf16_to_utf8(file, nm, sizeof(nm)) != 0) nm[0] = 0;
  if (index == 0xFFFFFFFFu) {
    const u32 total = extract_icons_common(nm, -1, nullptr, nullptr, 0);
    return (void*)(uintptr_t)total;
  }
  void* ico = nullptr;
  extract_icons_common(nm, (int)index, &ico, nullptr, 1);
  return ico;
}

void* TRT_GUEST_ABI shell_ExtractIconA(void* inst, const char* file, u32 index) {
  (void)inst;
  if (index == 0xFFFFFFFFu) {
    const u32 total = extract_icons_common(file ? file : "", -1, nullptr, nullptr, 0);
    return (void*)(uintptr_t)total;
  }
  void* ico = nullptr;
  extract_icons_common(file ? file : "", (int)index, &ico, nullptr, 1);
  return ico;
}


// ---- Tiramisu PIDL ---------------------------------------------------------
// The only PIDLs in the system are the ones SHGetFolderLocation creates
// (SHBrowseForFolderW returns NULL, so no real Windows PIDL ever arrives).
// Format: one SHITEMID, then the zero terminator.
//   SHITEMID: u16 cb (= 2 + 1 + payload), u8 type, payload...
//   type 0x31: payload is a NUL-terminated UTF-16 file path.
//   type 0x32: payload is a u32 CSIDL (virtual folder).
// SHGetPathFromIDListW/A decodes both; anything else returns FALSE.
constexpr u8 k_pidl_file = 0x31;
constexpr u8 k_pidl_csidl = 0x32;

void* pidl_from_path(const char* utf8_path) {
  u16 wide[k_max_path];
  u32 n = 0;
  for (; utf8_path[n] && n < k_max_path - 1; ++n) wide[n] = (u16)(u8)utf8_path[n];
  wide[n] = 0;
  const u16 cb = (u16)(2 + 1 + (n + 1) * 2);
  const size_t total = (size_t)cb + 2;
  u8* pidl = (u8*)malloc(total);
  if (!pidl) return nullptr;
  memcpy(pidl, &cb, 2);
  pidl[2] = k_pidl_file;
  memcpy(pidl + 3, wide, (n + 1) * 2);
  pidl[cb] = 0; pidl[cb + 1] = 0;
  return pidl;
}

void* pidl_from_csidl(u32 csidl) {
  const u16 cb = (u16)(2 + 1 + 4);
  const size_t total = (size_t)cb + 2;
  u8* pidl = (u8*)malloc(total);
  if (!pidl) return nullptr;
  memcpy(pidl, &cb, 2);
  pidl[2] = k_pidl_csidl;
  memcpy(pidl + 3, &csidl, 4);
  pidl[cb] = 0; pidl[cb + 1] = 0;
  return pidl;
}

// Decode a Tiramisu PIDL into a UTF-8 path. Returns 0 on success.
int pidl_to_path(const void* pidl, char* out, u32 cap) {
  if (!pidl || !out) return 1;
  const u8* p = (const u8*)pidl;
  u16 cb = 0;
  memcpy(&cb, p, 2);
  if (cb < 3) return 1;
  if (p[2] == k_pidl_file) {
    const u16* wide = (const u16*)(p + 3);
    const u32 max_chars = (cb - 3) / 2;
    u32 i = 0;
    for (; i < max_chars && wide[i] && i + 1 < cap; ++i) out[i] = (char)wide[i];
    out[i] = 0;
    return 0;
  }
  if (p[2] == k_pidl_csidl) {
    u32 csidl = 0;
    memcpy(&csidl, p + 3, 4);
    return csidl_path(csidl, out, cap);
  }
  return 1;
}

// ---- SHGetDesktopFolder / SHOpenFolderAndSelectItems (run111) -------------
// The desktop folder is the root of the Tiramisu PIDL namespace: parsing a
// display name yields a file PIDL, GetDisplayNameOf decodes it back.
// Enumeration/binding/view objects have no console surface and fail named.
static u32 TRT_GUEST_ABI desk_QueryInterface(void* self, const void* riid,
                                             void** ppv) {
  if (!ppv) return 0x80070057u;  // E_INVALIDARG
  *ppv = nullptr;
  if (!riid) return 0x80070057u;
  static const u8 iid_unknown[16] = {0};
  // IID_IShellFolder {000214E6-0000-0000-C000-000000000046}
  static const u8 iid_shell_folder[16] = {0xE6, 0x14, 0x02, 0x00, 0, 0, 0, 0,
                                          0xC0, 0, 0, 0, 0, 0, 0, 0x46};
  if (memcmp(riid, iid_unknown, 16) == 0 ||
      memcmp(riid, iid_shell_folder, 16) == 0) {
    *ppv = self;
    return 0;  // S_OK
  }
  return 0x80004002u;  // E_NOINTERFACE
}
static u32 TRT_GUEST_ABI desk_AddRef(void*) { return 2; }
static u32 TRT_GUEST_ABI desk_Release(void*) { return 1; }
static int TRT_GUEST_ABI desk_ParseDisplayName(void*, void*, void*,
                                               const u16* name, u32* eaten,
                                               void** ppidl, u32* attrs) {
  if (!name || !ppidl) return E_INVALIDARG_;
  *ppidl = nullptr;
  char p8[k_max_path];
  u32 i = 0;
  for (; name[i] && i + 1 < k_max_path; ++i) p8[i] = (char)name[i];
  p8[i] = 0;
  void* pidl = pidl_from_path(p8);
  if (!pidl) return (int)0x8007000Eu;  // E_OUTOFMEMORY
  *ppidl = pidl;
  if (eaten) *eaten = i;
  if (attrs) *attrs = 0;
  return S_OK_;
}
static int TRT_GUEST_ABI desk_EnumObjects(void*, void*, u32, void** ppenum) {
  if (ppenum) *ppenum = nullptr;
  return (int)0x80004001u;  // E_NOTIMPL
}
static int TRT_GUEST_ABI desk_BindToObject(void*, const void*, void*,
                                           const void*, void** ppv) {
  if (ppv) *ppv = nullptr;
  return (int)0x80004001u;
}
static int TRT_GUEST_ABI desk_CompareIDs(void*, i64, const void* a,
                                         const void* b) {
  char pa[k_max_path], pb[k_max_path];
  if (pidl_to_path(a, pa, sizeof(pa)) != 0 ||
      pidl_to_path(b, pb, sizeof(pb)) != 0)
    return E_INVALIDARG_;
  const int c = strcmp(pa, pb);
  if (c == 0) return S_OK_;
  // Sign lives in the HRESULT code field (low 16 bits).
  return c < 0 ? 0x0000FFFF : 0x00000001;
}
static int TRT_GUEST_ABI desk_CreateViewObject(void*, void*, const void*,
                                               void** ppv) {
  if (ppv) *ppv = nullptr;
  return (int)0x80004002u;  // E_NOINTERFACE: no Explorer view on console
}
static int TRT_GUEST_ABI desk_GetAttributesOf(void*, u32, const void**, u32* attrs) {
  if (!attrs) return E_INVALIDARG_;
  *attrs = 0;  // no SFGAO attributes claimed
  return S_OK_;
}
static int TRT_GUEST_ABI desk_GetUIObjectOf(void*, void*, u32, const void**,
                                           const void*, u32*, void** ppv) {
  if (ppv) *ppv = nullptr;
  return (int)0x80004002u;
}
static int TRT_GUEST_ABI desk_GetDisplayNameOf(void*, const void* pidl, u32,
                                               void* strret) {
  if (!strret) return E_INVALIDARG_;
  char p8[k_max_path];
  if (pidl_to_path(pidl, p8, sizeof(p8)) != 0) return E_INVALIDARG_;
  const u32 len = (u32)strlen(p8);
  u16* wide = (u16*)malloc(((size_t)len + 1) * sizeof(u16));
  if (!wide) return (int)0x8007000Eu;
  utf8_to_utf16(p8, wide, len + 1);
  u8* sr = (u8*)strret;  // STRRET: u32 uType, padding, union ptr at +8
  const u32 strret_wstr = 0;
  memcpy(sr, &strret_wstr, 4);
  memcpy(sr + 8, &wide, sizeof(wide));
  return S_OK_;
}
static int TRT_GUEST_ABI desk_SetNameOf(void*, void*, const void*, const u16*,
                                        u32, void** ppidl) {
  if (ppidl) *ppidl = nullptr;
  return (int)0x80004001u;  // E_NOTIMPL: desktop namespace is read-only
}
struct desk_vt { void* fns[13]; };
static desk_vt g_desk_vt = {
    (void*)&desk_QueryInterface, (void*)&desk_AddRef, (void*)&desk_Release,
    (void*)&desk_ParseDisplayName, (void*)&desk_EnumObjects,
    (void*)&desk_BindToObject, (void*)&desk_BindToObject,
    (void*)&desk_CompareIDs, (void*)&desk_CreateViewObject,
    (void*)&desk_GetAttributesOf, (void*)&desk_GetUIObjectOf,
    (void*)&desk_GetDisplayNameOf, (void*)&desk_SetNameOf};
static void* g_desk_obj = &g_desk_vt;

int TRT_GUEST_ABI shell_SHGetDesktopFolder(void** out) {
  if (!out) return E_INVALIDARG_;
  *out = &g_desk_obj;
  return S_OK_;
}

int TRT_GUEST_ABI shell_SHOpenFolderAndSelectItems(const void* pidl_folder,
                                                   u32 cidl,
                                                   const void** apidl,
                                                   u32 flags) {
  (void)pidl_folder; (void)cidl; (void)apidl; (void)flags;
  log_line("shell: SHOpenFolderAndSelectItems -> E_NOTIMPL "
           "(no Explorer window on console)");
  return (int)0x80004001u;  // E_NOTIMPL
}

// ---- SHGetSpecialFolderPathW/A (Wine shellpath.c: SHGetFolderPath + BOOL) --
int TRT_GUEST_ABI shell_SHGetSpecialFolderPathW(void* hwnd, u16* path,
                                                u32 csidl, int create) {
  u16 tmp[k_max_path];
  const int hr = shell_SHGetFolderPathW(
      hwnd, csidl | (create ? CSIDL_FLAG_CREATE : 0), nullptr, 0, tmp);
  if (hr != 0) return 0;
  u32 i = 0;
  for (; tmp[i]; ++i) path[i] = tmp[i];
  path[i] = 0;
  return 1;
}

int TRT_GUEST_ABI shell_SHGetSpecialFolderPathA(void* hwnd, char* path,
                                                u32 csidl, int create) {
  char tmp[k_max_path];
  const int hr = shell_SHGetFolderPathA(
      hwnd, csidl | (create ? CSIDL_FLAG_CREATE : 0), nullptr, 0, tmp);
  if (hr != 0) return 0;
  u32 i = 0;
  for (; tmp[i]; ++i) path[i] = tmp[i];
  path[i] = 0;
  return 1;
}

// ---- SHCreateDirectoryExA (A twin of the W form) --------------------------
int TRT_GUEST_ABI shell_SHCreateDirectoryExA(void* hwnd, const char* path,
                                             void* attr) {
  (void)hwnd; (void)attr;
  if (!path || !path[0]) return (int)0x8007000B;
  u16 wide[k_max_path];
  u32 i = 0;
  for (; path[i] && i < k_max_path - 1; ++i) wide[i] = (u16)(u8)path[i];
  wide[i] = 0;
  return shell_SHCreateDirectoryExW(hwnd, wide, attr);
}

// ---- SHGetFileInfoW/A ------------------------------------------------------
// Wine shell32_main.c, trimmed to what a game can observe on the console:
// stat the VFS file (unless USEFILEATTRIBUTES), fill display name, type
// name, attributes, and an icon handle for executables via the existing
// PE .rsrc extraction. SHFILEINFOW is 696 bytes on x64, SHFILEINFOA 356.
constexpr u32 SHGFI_ICON = 0x100;
constexpr u32 SHGFI_DISPLAYNAME = 0x200;
constexpr u32 SHGFI_TYPENAME = 0x400;
constexpr u32 SHGFI_ATTRIBUTES = 0x800;
constexpr u32 SHGFI_EXETYPE = 0x2000;
constexpr u32 SHGFI_PIDL = 0x8;
constexpr u32 SHGFI_USEFILEATTRIBUTES = 0x10;
constexpr u32 FILE_ATTRIBUTE_DIRECTORY_ = 0x10;
constexpr u32 FILE_ATTRIBUTE_NORMAL_ = 0x80;
constexpr u32 FILE_ATTRIBUTE_READONLY_ = 0x1;
constexpr u32 FILE_ATTRIBUTE_ARCHIVE_ = 0x20;

static void shfi_type_name(const char* path, bool is_dir, char* out, u32 cap) {
  if (is_dir) { snprintf(out, cap, "File Folder"); return; }
  const char* dot = nullptr;
  for (const char* p = path; *p; ++p) if (*p == '.') dot = p;
  if (!dot || !dot[1]) { snprintf(out, cap, "File"); return; }
  char ext[16];
  u32 i = 0;
  for (; dot[i + 1] && i < 14; ++i) {
    char c = dot[i + 1];
    ext[i] = (char)(c >= 'A' && c <= 'Z' ? c + 32 : c);
  }
  ext[i] = 0;
  if (!strcmp(ext, "exe")) snprintf(out, cap, "Application");
  else if (!strcmp(ext, "dll")) snprintf(out, cap, "Application Extension");
  else if (!strcmp(ext, "txt")) snprintf(out, cap, "Text Document");
  else if (!strcmp(ext, "bat") || !strcmp(ext, "cmd")) snprintf(out, cap, "Windows Batch File");
  else if (!strcmp(ext, "ico")) snprintf(out, cap, "Icon");
  else if (!strcmp(ext, "lnk")) snprintf(out, cap, "Shortcut");
  else if (!strcmp(ext, "zip")) snprintf(out, cap, "Compressed Folder");
  else if (!strcmp(ext, "ini") || !strcmp(ext, "cfg")) snprintf(out, cap, "Configuration File");
  else snprintf(out, cap, "%s File", ext);
}

// Returns the SHGFI_EXETYPE value for a PE file (Wine shgfi_get_exe_type):
// 0x4d5a for DOS/PIF, 0x5a4d for a PE exe, 0 for a DLL or a non-exe.
static u32 shfi_exe_type(const char* host_path) {
  FILE* f = fopen(host_path, "rb");
  if (!f) return 0;
  u8 head[64];
  const size_t got = fread(head, 1, sizeof(head), f);
  if (got < 2 || head[0] != 'M' || head[1] != 'Z') { fclose(f); return 0; }
  if (got < 64) { fclose(f); return 0x4d5a; }
  u32 lfanew = 0;
  memcpy(&lfanew, head + 60, 4);
  if (fseek(f, (long)lfanew, SEEK_SET) != 0) { fclose(f); return 0x4d5a; }
  u8 sig[4];
  if (fread(sig, 1, 4, f) != 4 || sig[0] != 'P' || sig[1] != 'E') {
    fclose(f);
    return 0x4d5a;
  }
  u16 chars = 0;
  if (fread(&chars, 1, 2, f) != 2) { fclose(f); return 0x5a4d; }
  // FileHeader follows the 4-byte signature; Characteristics is at +18
  // from the COFF header start. We read 20 bytes of COFF header total.
  u8 coff[20];
  if (fseek(f, (long)lfanew + 4, SEEK_SET) != 0) { fclose(f); return 0x5a4d; }
  if (fread(coff, 1, 20, f) != 20) { fclose(f); return 0x5a4d; }
  u16 characteristics = 0;
  memcpy(&characteristics, coff + 18, 2);
  fclose(f);
  if (characteristics & 0x2000) return 0;  // IMAGE_FILE_DLL
  return 0x5a4d;
}

struct shfi_fill {
  bool is_dir;
  u32 attributes;
  char display[260];
  char type[80];
  void* icon;
  int icon_index;
};

static bool shfi_stat(const char* host_path, bool* is_dir, bool* readonly) {
#ifdef _WIN32
  struct _stat st;
  if (_stat(host_path, &st) != 0) return false;
  *is_dir = (st.st_mode & _S_IFDIR) != 0;
  *readonly = (st.st_mode & 0222) == 0;
  return true;
#else
  struct stat st;
  if (stat(host_path, &st) != 0) return false;
  *is_dir = S_ISDIR(st.st_mode);
  *readonly = (st.st_mode & 0222) == 0;
  return true;
#endif
}

static bool shfi_resolve(const char* guest_utf8, u32 file_attrs, u32 flags,
                         shfi_fill* out, char* host_out, size_t host_cap) {
  memset(out, 0, sizeof(*out));
  out->icon_index = 0;
  if (flags & SHGFI_USEFILEATTRIBUTES) {
    out->is_dir = (file_attrs & FILE_ATTRIBUTE_DIRECTORY_) != 0;
    out->attributes = file_attrs ? file_attrs : FILE_ATTRIBUTE_NORMAL_;
    const char* base = guest_utf8;
    for (const char* p = guest_utf8; *p; ++p)
      if (*p == '\\' || *p == '/') base = p + 1;
    snprintf(out->display, sizeof(out->display), "%s", base);
    shfi_type_name(guest_utf8, out->is_dir, out->type, sizeof(out->type));
    return true;
  }
  u16 wide[k_max_path];
  u32 i = 0;
  for (; guest_utf8[i] && i < k_max_path - 1; ++i) wide[i] = (u16)(u8)guest_utf8[i];
  wide[i] = 0;
  if (trt_vfs_resolve_utf16(wide, host_out, host_cap) != 0) return false;
  bool is_dir = false, readonly = false;
  if (!shfi_stat(host_out, &is_dir, &readonly)) return false;
  out->is_dir = is_dir;
  out->attributes = FILE_ATTRIBUTE_ARCHIVE_;
  if (out->is_dir) out->attributes = FILE_ATTRIBUTE_DIRECTORY_;
  if (readonly) out->attributes |= FILE_ATTRIBUTE_READONLY_;
  const char* base = guest_utf8;
  for (const char* p = guest_utf8; *p; ++p)
    if (*p == '\\' || *p == '/') base = p + 1;
  snprintf(out->display, sizeof(out->display), "%s", base);
  shfi_type_name(guest_utf8, out->is_dir, out->type, sizeof(out->type));
  return true;
}

u64 TRT_GUEST_ABI shell_SHGetFileInfoW(const u16* path, u32 file_attrs,
                                       void* psfi, u32 psfi_size, u32 flags) {
  if (!path) return 0;
  if (flags == SHGFI_EXETYPE) {
    char host[1024];
    u16 wide[k_max_path];
    u32 i = 0;
    for (; path[i] && i < k_max_path - 1; ++i) wide[i] = path[i];
    wide[i] = 0;
    if (trt_vfs_resolve_utf16(wide, host, sizeof(host)) != 0) return 0;
    return shfi_exe_type(host);
  }
  if (!psfi || psfi_size < 696) return 0;
  char guest8[512];
  if (flags & SHGFI_PIDL) {
    if (pidl_to_path(path, guest8, sizeof(guest8)) != 0) return 0;
  } else {
    if (trt_utf16_to_utf8(path, guest8, sizeof(guest8)) != 0) return 0;
  }
  char host[1024];
  shfi_fill f;
  if (!shfi_resolve(guest8, file_attrs, flags, &f, host, sizeof(host))) return 0;
  u8* s = (u8*)psfi;
  memset(s, 0, 696);
  void* icon = nullptr;
  if ((flags & SHGFI_ICON) && !f.is_dir) {
    const std::vector<pe_icon_dim> icons = scan_pe_group_icons(guest8);
    if (!icons.empty()) icon = trt_user32_icon_alloc(icons[0].w, icons[0].h);
  }
  memcpy(s + 0, &icon, 8);
  const i32 zero = 0;
  memcpy(s + 8, &zero, 4);
  if (flags & SHGFI_ATTRIBUTES) memcpy(s + 12, &f.attributes, 4);
  if (flags & SHGFI_DISPLAYNAME) {
    u16 w[260];
    utf8_to_utf16(f.display, w, 260);
    memcpy(s + 16, w, 520);
  }
  if (flags & SHGFI_TYPENAME) {
    u16 w[80];
    utf8_to_utf16(f.type, w, 80);
    memcpy(s + 536, w, 160);
  }
  return 1;
}

u64 TRT_GUEST_ABI shell_SHGetFileInfoA(const char* path, u32 file_attrs,
                                       void* psfi, u32 psfi_size, u32 flags) {
  if (!path) return 0;
  if (flags == SHGFI_EXETYPE) {
    char host[1024];
    u16 wide[k_max_path];
    u32 i = 0;
    for (; path[i] && i < k_max_path - 1; ++i) wide[i] = (u16)(u8)path[i];
    wide[i] = 0;
    if (trt_vfs_resolve_utf16(wide, host, sizeof(host)) != 0) return 0;
    return shfi_exe_type(host);
  }
  if (!psfi || psfi_size < 356) return 0;
  char guest8[512];
  if (flags & SHGFI_PIDL) {
    if (pidl_to_path((const void*)path, guest8, sizeof(guest8)) != 0) return 0;
  } else {
    snprintf(guest8, sizeof(guest8), "%s", path);
  }
  char host[1024];
  shfi_fill f;
  if (!shfi_resolve(guest8, file_attrs, flags, &f, host, sizeof(host))) return 0;
  u8* s = (u8*)psfi;
  memset(s, 0, 356);
  void* icon = nullptr;
  if ((flags & SHGFI_ICON) && !f.is_dir) {
    const std::vector<pe_icon_dim> icons = scan_pe_group_icons(guest8);
    if (!icons.empty()) icon = trt_user32_icon_alloc(icons[0].w, icons[0].h);
  }
  memcpy(s + 0, &icon, 8);
  const i32 zero = 0;
  memcpy(s + 8, &zero, 4);
  if (flags & SHGFI_ATTRIBUTES) memcpy(s + 12, &f.attributes, 4);
  if (flags & SHGFI_DISPLAYNAME)
    memcpy(s + 16, f.display, strlen(f.display) + 1);
  if (flags & SHGFI_TYPENAME)
    memcpy(s + 276, f.type, strlen(f.type) + 1);
  return 1;
}

// ---- DragQueryPoint / DragQueryFileA ---------------------------------------
// DragQueryFileW hands back synthetic records (no real HDROP), so
// DragQueryPoint reads the DROPFILES struct when the caller really passes
// one, and reports (0,0)/FALSE otherwise — the honest answer for a
// synthetic drop.
struct dropfiles_hdr { u32 size; int x; int y; u32 f_nc; int f_wide; };

int TRT_GUEST_ABI shell_DragQueryPoint(void* hdrop, int* pt) {
  if (!hdrop || !pt) return 0;
  const dropfiles_hdr* d = (const dropfiles_hdr*)hdrop;
  if (d->size < 20) return 0;
  pt[0] = d->x;
  pt[1] = d->y;
  return 1;
}

u32 TRT_GUEST_ABI shell_DragQueryFileA(void* hdrop, u32 idx, char* buf, u32 cch) {
  (void)hdrop; (void)idx;
  if (buf && cch > 0) buf[0] = 0;
  return 0;
}

// ---- SHFileOperationA (A twin of the named-failure W form) ----------------
int TRT_GUEST_ABI shell_SHFileOperationA(void* op) {
  return shell_SHFileOperationW(op);
}

// ---- Shell_NotifyIconA (A twin of the W form) ------------------------------
int TRT_GUEST_ABI shell_Shell_NotifyIconA(u32 msg, void* nid) {
  return shell_Shell_NotifyIconW(msg, nid);
}

// ---- SHAppBarMessage -------------------------------------------------------
// No taskbar on the console. ABM_GETSTATE reports no autohide /
// always-on-top; ABM_GETTASKBARPOS reports an empty bottom-edge rect;
// everything else is accepted as a no-op or fails visibly.
int TRT_GUEST_ABI shell_SHAppBarMessage(u32 msg, void* data) {
  // APPBARDATA (x64): cbSize u32@0, hWnd ptr@8, uCallbackMessage u32@16,
  // uEdge u32@20, rc RECT (4xi32)@24, lParam i64@40.
  if (!data) return 0;
  u8* d = (u8*)data;
  switch (msg) {
    case 4:  // ABM_GETSTATE
      return 0;
    case 5: {  // ABM_GETTASKBARPOS
      u32 edge = 3;  // ABE_BOTTOM
      memcpy(d + 20, &edge, 4);
      i32 rect[4] = {0, 0, 0, 0};
      memcpy(d + 24, rect, 16);
      return 1;
    }
    case 7:  // ABM_GETAUTOHIDEBAR
      return 0;
    case 0: case 1: case 2: case 3: case 6: case 8: case 9: case 10:
      return 1;  // accepted, no taskbar to move
    default: {
      char line[96];
      snprintf(line, sizeof(line), "shell: SHAppBarMessage msg=%u -> FALSE (unknown)", msg);
      log_line(line);
      return 0;
    }
  }
}

// ---- SHChangeNotify / Register / Deregister --------------------------------
// No shell to notify: SHChangeNotify logs and returns (broadcast with no
// listeners is a no-op). Register/Deregister keep a small real table so a
// game that registers then deregisters sees its own id come back.
struct change_reg { u32 event; u32 flags; int used; };
static change_reg g_change_regs[32];

void TRT_GUEST_ABI shell_SHChangeNotify(u32 event, u32 flags, const void* item1,
                                        const void* item2) {
  (void)item1; (void)item2;
  char line[128];
  snprintf(line, sizeof(line),
           "shell: SHChangeNotify event=0x%x flags=0x%x (no shell listeners)", event, flags);
  log_line(line);
}

u32 TRT_GUEST_ABI shell_SHChangeNotifyRegister(void* hwnd, u32 sources, u32 events,
                                               u32 msg, u32 entries, void* items) {
  (void)hwnd; (void)sources; (void)msg; (void)entries; (void)items;
  for (u32 i = 0; i < 32; ++i) {
    if (!g_change_regs[i].used) {
      g_change_regs[i].used = 1;
      g_change_regs[i].event = events;
      g_change_regs[i].flags = sources;
      return i + 1;
    }
  }
  return 0;
}

int TRT_GUEST_ABI shell_SHChangeNotifyDeregister(u32 id) {
  if (id == 0 || id > 32) return 0;
  if (!g_change_regs[id - 1].used) return 0;
  g_change_regs[id - 1].used = 0;
  return 1;
}

// ---- SHCreateStdEnumFmtEtc (shell32 #74) -----------------------------------
// A real IEnumFORMATETC over a caller-supplied FORMATETC array (x64:
// cfFormat u16@0, ptd ptr@8, dwAspect u32@16, lindex i32@20, tymed u32@24).
struct fmtetc_enum {
  void** vtbl;
  u32 ref;
  u32 count;
  u32 index;
  u8 items[1];
};

static u32 TRT_GUEST_ABI fmtetc_QueryInterface(void*, const void*, void**) { return (u32)0x80004002; }
static u32 TRT_GUEST_ABI fmtetc_AddRef(void* self) {
  auto* e = (fmtetc_enum*)self;
  return ++e->ref;
}
static u32 TRT_GUEST_ABI fmtetc_Release(void* self) {
  auto* e = (fmtetc_enum*)self;
  if (--e->ref == 0) { free(e); return 0; }
  return e->ref;
}
static int TRT_GUEST_ABI fmtetc_Next(void* self, u32 celt, void* rgelt, u32* fetched) {
  auto* e = (fmtetc_enum*)self;
  u32 got = 0;
  while (got < celt && e->index < e->count) {
    memcpy((u8*)rgelt + (size_t)got * 32, e->items + (size_t)e->index * 32, 32);
    ++e->index;
    ++got;
  }
  if (fetched) *fetched = got;
  return got == celt ? 0 : 1;  // S_OK : S_FALSE
}
static int TRT_GUEST_ABI fmtetc_Skip(void* self, u32 celt) {
  auto* e = (fmtetc_enum*)self;
  const u32 avail = e->count - e->index;
  if (celt > avail) { e->index = e->count; return 1; }
  e->index += celt;
  return 0;
}
static int TRT_GUEST_ABI fmtetc_Reset(void* self) {
  ((fmtetc_enum*)self)->index = 0;
  return 0;
}
static int TRT_GUEST_ABI fmtetc_Clone(void* self, void** out) {
  auto* e = (fmtetc_enum*)self;
  if (!out) return (int)0x80070057;
  *out = nullptr;
  auto* c = (fmtetc_enum*)malloc(sizeof(fmtetc_enum) + (size_t)e->count * 32);
  if (!c) return (int)0x8007000E;
  *c = *e;
  c->ref = 1;
  memcpy(c->items, e->items, (size_t)e->count * 32);
  *out = c;
  return 0;
}

static void* g_fmtetc_vtbl[7] = {
    (void*)&fmtetc_QueryInterface, (void*)&fmtetc_AddRef,
    (void*)&fmtetc_Release, (void*)&fmtetc_Next,
    (void*)&fmtetc_Skip, (void*)&fmtetc_Reset, (void*)&fmtetc_Clone};

int TRT_GUEST_ABI shell_SHCreateStdEnumFmtEtc(u32 count, const void* items,
                                              void** out) {
  if (!out) return (int)0x80070057;
  *out = nullptr;
  if (count > 1024) return (int)0x80070057;
  auto* e = (fmtetc_enum*)malloc(sizeof(fmtetc_enum) + (size_t)count * 32);
  if (!e) return (int)0x8007000E;
  e->vtbl = g_fmtetc_vtbl;
  e->ref = 1;
  e->count = count;
  e->index = 0;
  if (items && count) memcpy(e->items, items, (size_t)count * 32);
  *out = e;
  return 0;
}

// ---- SHGetFolderLocation / SHGetSpecialFolderLocation ----------------------
// Wine shellpath.c: virtual folders get their own PIDL; everything else is
// SHGetFolderPathW + a PIDL built from the path. Our PIDLs round-trip
// through SHGetPathFromIDListW/A below.
int TRT_GUEST_ABI shell_SHGetFolderLocation(void* hwnd, int csidl, void* token,
                                            u32 reserved, void** ppidl) {
  (void)hwnd; (void)token;
  if (!ppidl) return (int)0x80070057;
  if (reserved) return (int)0x80070057;
  *ppidl = nullptr;
  const u32 base = (u32)csidl & 0xFFFF;
  switch (base) {
    case 0x0000: case 0x0011: case 0x0012: case 0x0013: case 0x0014:
    case 0x0022: case 0x0023: {
      // virtual folders (Desktop, Drives, Network, Controls, BitBucket...)
      *ppidl = pidl_from_csidl(base);
      return *ppidl ? 0 : (int)0x8007000E;
    }
    default: {
      char p8[k_max_path];
      if (csidl_path((u32)csidl, p8, sizeof(p8)) != 0) return (int)0x80004005;
      *ppidl = pidl_from_path(p8);
      return *ppidl ? 0 : (int)0x8007000E;
    }
  }
}

int TRT_GUEST_ABI shell_SHGetSpecialFolderLocation(void* hwnd, int csidl,
                                                   void** ppidl) {
  return shell_SHGetFolderLocation(hwnd, csidl, nullptr, 0, ppidl);
}

}  // namespace

extern "C" {
int TRT_STDCALL trt_GetDiskFreeSpaceExW(const u16*, u64*, u64*, u64*);

int trt_bridge_register_shell(void) {
  static const trt_named_fn k_fns[] = {
      {"SHGetFolderPathW", (void*)&shell_SHGetFolderPathW},
      {"SHGetFolderPathA", (void*)&shell_SHGetFolderPathA},
      {"SHGetKnownFolderPath", (void*)&shell_SHGetKnownFolderPath},
      {"SHGetMalloc", (void*)&shell_SHGetMalloc},
      {"ShellExecuteExW", (void*)&shell_ShellExecuteExW},
      {"ShellExecuteExA", (void*)&shell_ShellExecuteExA},
      {"ShellExecuteW", (void*)&shell_ShellExecuteW},
      {"ShellExecuteA", (void*)&shell_ShellExecuteA},
      {"ILFree", (void*)&shell_ILFree},
      {"SHCreateDirectoryExW", (void*)&shell_SHCreateDirectoryExW},
      {"CommandLineToArgvW", (void*)&shell_CommandLineToArgvW},
      {"SHFileOperationW", (void*)&shell_SHFileOperationW},
      {"DragAcceptFiles", (void*)&shell_DragAcceptFiles},
      {"DragQueryFileW", (void*)&shell_DragQueryFileW},
      {"DragFinish", (void*)&shell_DragFinish},
      {"SHBrowseForFolderW", (void*)&shell_SHBrowseForFolderW},
      {"SHBrowseForFolderA", (void*)&shell_SHBrowseForFolderA},
      {"SHGetPathFromIDListW", (void*)&shell_SHGetPathFromIDListW},
      {"SHCreateItemFromParsingName", (void*)&shell_SHCreateItemFromParsingName},
      {"SHGetPropertyStoreForWindow", (void*)&shell_SHGetPropertyStoreForWindow},
      {"SetCurrentProcessExplicitAppUserModelID",
       (void*)&shell_SetCurrentProcessExplicitAppUserModelID},
      {"Shell_NotifyIconGetRect", (void*)&shell_Shell_NotifyIconGetRect},
      {"Shell_NotifyIconW", (void*)&shell_Shell_NotifyIconW},
      {"Shell_NotifyIconA", (void*)&shell_Shell_NotifyIconA},
      {"SHGetSpecialFolderPathW", (void*)&shell_SHGetSpecialFolderPathW},
      {"SHGetSpecialFolderPathA", (void*)&shell_SHGetSpecialFolderPathA},
      {"SHCreateDirectoryExA", (void*)&shell_SHCreateDirectoryExA},
      {"SHGetFileInfoW", (void*)&shell_SHGetFileInfoW},
      {"SHGetFileInfoA", (void*)&shell_SHGetFileInfoA},
      {"DragQueryPoint", (void*)&shell_DragQueryPoint},
      {"DragQueryFileA", (void*)&shell_DragQueryFileA},
      {"SHFileOperationA", (void*)&shell_SHFileOperationA},
      {"SHAppBarMessage", (void*)&shell_SHAppBarMessage},
      {"SHChangeNotify", (void*)&shell_SHChangeNotify},
      {"SHChangeNotifyRegister", (void*)&shell_SHChangeNotifyRegister},
      {"#2", (void*)&shell_SHChangeNotifyRegister},
      {"SHChangeNotifyDeregister", (void*)&shell_SHChangeNotifyDeregister},
      {"#4", (void*)&shell_SHChangeNotifyDeregister},
      {"SHCreateStdEnumFmtEtc", (void*)&shell_SHCreateStdEnumFmtEtc},
      {"#74", (void*)&shell_SHCreateStdEnumFmtEtc},
      {"SHGetFolderLocation", (void*)&shell_SHGetFolderLocation},
      {"SHGetDesktopFolder", (void*)&shell_SHGetDesktopFolder},
      {"SHOpenFolderAndSelectItems",
       (void*)&shell_SHOpenFolderAndSelectItems},
      {"SHGetSpecialFolderLocation", (void*)&shell_SHGetSpecialFolderLocation},
      {"SHGetPathFromIDListA", (void*)&shell_SHGetPathFromIDListA},
      {"ExtractIconExW", (void*)&shell_ExtractIconExW},
      {"ExtractIconExA", (void*)&shell_ExtractIconExA},
      {"ExtractIconW", (void*)&shell_ExtractIconW},
      {"ExtractIconA", (void*)&shell_ExtractIconA},
  };
  trt_module_register("shell32.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  static const trt_named_fn k_shell_only[] = {
      {"SHGetDiskFreeSpaceExW", (void*)&trt_GetDiskFreeSpaceExW},
      {"SHGetSettings", (void*)&shell_SHGetSettings},
  };
  trt_module_register("shell32.dll", TRT_ROUTE_BUILTIN, k_shell_only,
                      (int)(sizeof(k_shell_only) / sizeof(k_shell_only[0])));
  // shfolder.dll is a thin shim onto SHGetFolderPath — same export set
  trt_module_register("shfolder.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  return 0;
}

}  // extern "C"
