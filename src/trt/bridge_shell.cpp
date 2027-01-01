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
//   R9 slice 1: the full filesystem CSIDL set is mapped (0x001D-0x0021
//   were mis-mapped to Public folders/Desktop); CSIDL_FLAG_* bits
//   (0xFF00) are masked before lookup. Virtual CSIDLs (DRIVES, NETWORK,
//   CONTROLS, PRINTERS, BITBUCKET, CONNECTIONS, INTERNET) fail visibly
//   with the csidl in the log -- there is no such folder on console.
//
// SHGetKnownFolderPath maps FOLDERID_* GUIDs by FULL 16-byte compare
// (R9 slice 1; the old 8-byte match also hid wrong GUID tails for
// SavedGames/ProgramData/ProgramFilesX86 -- now the real GUIDs).
//
// Both wide and ANSI entry points fill a MAX_PATH (260) buffer.
// Directory creation rule (should_create_folder): create when
// CSIDL_FLAG_CREATE/KF_FLAG_CREATE is set, or for profile-class
// folders (under C:\users\player, C:\Users\Public, C:\ProgramData)
// on a current-path query -- real Windows profile dirs always exist.
// A default-path query (SHGFP_TYPE_DEFAULT / KF_FLAG_DEFAULT_PATH)
// without CREATE never creates anything.
//
// SHFileOperationA/W is a real VFS copy/move/delete/rename (R9 slice
// 1), not the old 0xDE7A named failure. See the fileop section.
#include "bridge_shell.h"
#include "shell_link.h"  // R9 slice 2: .lnk resolution
#include "bridge_user32.h"
#include "pe.h"
#include "thunk.h"
#include "trt.h"

#include <stdio.h>
#include <stdlib.h>

// bridge_ole.cpp: CoTaskMemAlloc's plain-C twin, for paths the guest frees
// with CoTaskMemFree (see SHGetKnownFolderPath below).
extern "C" void* trt_cotask_alloc(u32 bytes);
#include <string.h>
#include <string>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <direct.h>  // _mkdir/_rmdir
#include <io.h>      // _findfirst (SHFileOperation enumeration)
#include <sys/stat.h>  // struct _stat (shfi_stat)
#else
#include <sys/stat.h>
#include <sys/types.h>
#include <dirent.h>  // opendir (SHFileOperation enumeration)
#include <errno.h>
#include <unistd.h>  // rmdir/unlink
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

// csidl -> guest path (utf8). Returns 0 = known, 1 = unsupported (named).
// CSIDL_FLAG_* bits (CREATE 0x8000, DONT_VERIFY 0x4000, DONT_UNEXPAND
// 0x2000, NO_ALIAS 0x1000, PER_USER_INIT 0x0800) live in the high byte;
// mask them off so a flagged query still hits its folder (R9 slice 1:
// previously only 0x8000 was stripped, so DONT_VERIFY E_FAILed).
int csidl_path(u32 csidl, char* out, u32 cap) {
  struct entry { u32 id; const char* path; };
  static const entry table[] = {
      {0x0000, "C:\\users\\player\\Desktop"},              // DESKTOP
      {0x0002, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs"},  // PROGRAMS
      {0x0005, "C:\\users\\player\\Documents"},            // PERSONAL
      {0x0006, "C:\\users\\player\\Favorites"},            // FAVORITES
      {0x0007, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs\\Startup"},  // STARTUP
      {0x0008, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Recent"},   // RECENT
      {0x0009, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\SendTo"},   // SENDTO
      {0x000B, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu"},  // STARTMENU
      {0x000C, "C:\\users\\player\\Documents"},            // MYDOCUMENTS (alias of PERSONAL)
      {0x000D, "C:\\users\\player\\Music"},                // MYMUSIC
      {0x000E, "C:\\users\\player\\Videos"},               // MYVIDEO
      {0x0010, "C:\\users\\player\\Desktop"},              // DESKTOPDIRECTORY
      {0x0013, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Network Shortcuts"},  // NETHOOD
      {0x0014, "C:\\Windows\\Fonts"},                      // FONTS
      {0x0015, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Templates"},  // TEMPLATES
      {0x0016, "C:\\ProgramData\\Microsoft\\Windows\\Start Menu"},           // COMMON_STARTMENU
      {0x0017, "C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs"},  // COMMON_PROGRAMS
      {0x0018, "C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs\\Startup"},  // COMMON_STARTUP
      {0x0019, "C:\\Users\\Public\\Desktop"},              // COMMON_DESKTOPDIRECTORY
      {0x001A, "C:\\users\\player\\AppData\\Roaming"},     // APPDATA (roaming)
      {0x001B, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Printer Shortcuts"},  // PRINTHOOD
      {0x001C, "C:\\users\\player\\AppData\\Local"},       // LOCAL_APPDATA
      {0x001D, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs\\Startup"},  // ALTSTARTUP
      {0x001E, "C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs\\Startup"},  // COMMON_ALTSTARTUP
      {0x001F, "C:\\Users\\Public\\Favorites"},            // COMMON_FAVORITES
      {0x0020, "C:\\users\\player\\AppData\\Local\\Microsoft\\Windows\\INetCache"},    // INTERNET_CACHE
      {0x0021, "C:\\users\\player\\AppData\\Local\\Microsoft\\Windows\\INetCookies"},  // COOKIES
      {0x0022, "C:\\users\\player\\AppData\\Local\\Microsoft\\Windows\\History"},      // HISTORY
      {0x0023, "C:\\ProgramData"},                        // COMMON_APPDATA
      {0x0024, "C:\\Windows"},                            // WINDOWS
      {0x0025, "C:\\Windows\\System32"},                  // SYSTEM
      {0x0026, "C:\\Program Files"},                      // PROGRAM_FILES
      {0x0027, "C:\\users\\player\\Pictures"},             // MYPICTURES
      {0x0028, "C:\\users\\player"},                       // PROFILE
      {0x0029, "C:\\Windows\\SysWOW64"},                  // SYSTEMX86
      {0x002A, "C:\\Program Files (x86)"},                // PROGRAM_FILESX86
      {0x002B, "C:\\Program Files\\Common Files"},        // PROGRAM_FILES_COMMON
      {0x002C, "C:\\Program Files (x86)\\Common Files"},  // PROGRAM_FILES_COMMONX86
      {0x002D, "C:\\ProgramData\\Microsoft\\Windows\\Templates"},  // COMMON_TEMPLATES
      {0x002E, "C:\\Users\\Public\\Documents"},            // COMMON_DOCUMENTS
      {0x002F, "C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs\\Administrative Tools"},  // COMMON_ADMINTOOLS
      {0x0030, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs\\Administrative Tools"},  // ADMINTOOLS
      {0x0035, "C:\\Users\\Public\\Music"},                // COMMON_MUSIC
      {0x0036, "C:\\Users\\Public\\Pictures"},             // COMMON_PICTURES
      {0x0037, "C:\\Users\\Public\\Videos"},               // COMMON_VIDEO
      {0x003B, "C:\\users\\player\\AppData\\Local\\Microsoft\\Windows\\Burn\\Burn"},  // CDBURN_AREA
  };
  const u32 base = csidl & 0xFFu;
  for (const entry& e : table) {
    if (e.id == base) {
      snprintf(out, cap, "%s", e.path);
      return 0;
    }
  }
  // Virtual CSIDLs (INTERNET 0x01, CONTROLS 0x03, PRINTERS 0x04,
  // BITBUCKET 0x0A, DRIVES 0x11, NETWORK 0x12, CONNECTIONS 0x31) and
  // anything unknown: no filesystem path exists; caller logs + E_FAILs.
  return 1;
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

// Profile-class folders always exist on a real Windows profile, so a
// current-path query materializes them (games probing AppData\Roaming
// must never walk past root). Everything else is created only when the
// caller explicitly asked (CSIDL_FLAG_CREATE / KF_FLAG_CREATE), and a
// default-path query without CREATE creates nothing (R9 slice 1: this
// used to create unconditionally, so a read-only probe grew trees).
bool is_profile_class(const char* guest_path) {
  static const char* prefixes[] = {"C:\\users\\player", "C:\\Users\\Public",
                                   "C:\\ProgramData"};
  for (const char* p : prefixes) {
    const size_t n = strlen(p);
    if (strncmp(guest_path, p, n) == 0 &&
        (guest_path[n] == 0 || guest_path[n] == '\\'))
      return true;
  }
  return false;
}

bool should_create_folder(const char* guest_path, bool flag_create,
                          bool default_path_query) {
  if (flag_create) return true;
  if (default_path_query) return false;
  return is_profile_class(guest_path);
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
  const bool flag_create = ((csidl | flags) & CSIDL_FLAG_CREATE) != 0;
  // flags is SHGFP_TYPE: 0 = CURRENT, 1 = DEFAULT (default-path query).
  if (should_create_folder(p8, flag_create, flags == 1)) ensure_dir(p8);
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
  const bool flag_create = ((csidl | flags) & CSIDL_FLAG_CREATE) != 0;
  if (should_create_folder(path_out, flag_create, flags == 1))
    ensure_dir(path_out);
  char line[160];
  snprintf(line, sizeof(line), "shell: SHGetFolderPathA csidl=0x%x -> %s",
           csidl, path_out);
  log_line(line);
  return S_OK_;
}

// ---- FOLDERID GUIDs: FULL 16-byte compare (R9 slice 1) ----
// The old table matched only Data1/Data2/Data3 (8 bytes), which both
// accepted near-miss GUIDs and hid wrong tails in its own comments:
// SavedGames was {4C5C32FA-BB47-4C5C-...} (real: 4C5C32FF-BB9D-43B0-...,
// wrong even in the matched bytes, so the real GUID never resolved),
// ProgramData and ProgramFilesX86 tails were also wrong. GUIDs below
// are the knownfolders.h values, verified against Microsoft's
// KNOWNFOLDERID reference 2026-12-22.
struct guid8 { u32 a; u16 b, c; };
int knownfolder_path(const u8* g, char* out, u32 cap) {
  struct entry { u32 a; u16 b, c; u8 d[8]; const char* path; };
  static const entry table[] = {
      // FOLDERID_Documents {FDD39AD0-238F-46AF-ADB4-6C85480369C7}
      {0xFDD39AD0u, 0x238F, 0x46AF, {0xAD,0xB4,0x6C,0x85,0x48,0x03,0x69,0xC7}, "C:\\users\\player\\Documents"},
      // FOLDERID_LocalAppData {F1B32785-6FBA-4FCF-9D55-7B8E7F157091}
      {0xF1B32785u, 0x6FBA, 0x4FCF, {0x9D,0x55,0x7B,0x8E,0x7F,0x15,0x70,0x91}, "C:\\users\\player\\AppData\\Local"},
      // FOLDERID_Profile {5E6C858F-0E22-4760-9AFE-EA3317B67173}
      {0x5E6C858Fu, 0x0E22, 0x4760, {0x9A,0xFE,0xEA,0x33,0x17,0xB6,0x71,0x73}, "C:\\users\\player"},
      // FOLDERID_RoamingAppData {3EB685DB-65F9-4CF6-A03A-E3EF65729F3D}
      {0x3EB685DBu, 0x65F9, 0x4CF6, {0xA0,0x3A,0xE3,0xEF,0x65,0x72,0x9F,0x3D}, "C:\\users\\player\\AppData\\Roaming"},
      // FOLDERID_ProgramData {62AB5D82-FDC1-4DC3-A9DD-070D1D495D97}
      {0x62AB5D82u, 0xFDC1, 0x4DC3, {0xA9,0xDD,0x07,0x0D,0x1D,0x49,0x5D,0x97}, "C:\\ProgramData"},
      // FOLDERID_SavedGames {4C5C32FF-BB9D-43B0-B5B4-2D72E54EAAA4}
      {0x4C5C32FFu, 0xBB9D, 0x43B0, {0xB5,0xB4,0x2D,0x72,0xE5,0x4E,0xAA,0xA4}, "C:\\users\\player\\Saved Games"},
      // FOLDERID_LocalAppDataLow {A520A1A4-1780-4FF6-BD18-167343C5AF16}
      // (Unity Application.persistentDataPath)
      {0xA520A1A4u, 0x1780, 0x4FF6, {0xBD,0x18,0x16,0x73,0x43,0xC5,0xAF,0x16}, "C:\\users\\player\\AppData\\LocalLow"},
      // FOLDERID_Desktop {B4BFCC3A-DB2C-424C-B029-7FE99A87C641}
      {0xB4BFCC3Au, 0xDB2C, 0x424C, {0xB0,0x29,0x7F,0xE9,0x9A,0x87,0xC6,0x41}, "C:\\users\\player\\Desktop"},
      // FOLDERID_Pictures {33E28130-4E1E-4676-835A-98395C3BC3BB}
      {0x33E28130u, 0x4E1E, 0x4676, {0x83,0x5A,0x98,0x39,0x5C,0x3B,0xC3,0xBB}, "C:\\users\\player\\Pictures"},
      // FOLDERID_Music {4BD8D571-6D19-48D3-BE97-422220080E43}
      {0x4BD8D571u, 0x6D19, 0x48D3, {0xBE,0x97,0x42,0x22,0x20,0x08,0x0E,0x43}, "C:\\users\\player\\Music"},
      // FOLDERID_Videos {18989B1D-99B5-455B-841C-AB7C74E4DDFC}
      {0x18989B1Du, 0x99B5, 0x455B, {0x84,0x1C,0xAB,0x7C,0x74,0xE4,0xDD,0xFC}, "C:\\users\\player\\Videos"},
      // FOLDERID_Downloads {374DE290-123F-4565-9164-39C4925E467B}
      {0x374DE290u, 0x123F, 0x4565, {0x91,0x64,0x39,0xC4,0x92,0x5E,0x46,0x7B}, "C:\\users\\player\\Downloads"},
      // FOLDERID_Public {DFDF76A2-C82A-4D63-906A-5644AC457385}
      {0xDFDF76A2u, 0xC82A, 0x4D63, {0x90,0x6A,0x56,0x44,0xAC,0x45,0x73,0x85}, "C:\\Users\\Public"},
      // FOLDERID_ProgramFiles {905E63B6-C1BF-494E-B29C-65B732D3D21A}
      {0x905E63B6u, 0xC1BF, 0x494E, {0xB2,0x9C,0x65,0xB7,0x32,0xD3,0xD2,0x1A}, "C:\\Program Files"},
      // FOLDERID_ProgramFilesX86 {7C5A40EF-A0FB-4BFC-874A-C0F2E0B9FA8E}
      {0x7C5A40EFu, 0xA0FB, 0x4BFC, {0x87,0x4A,0xC0,0xF2,0xE0,0xB9,0xFA,0x8E}, "C:\\Program Files (x86)"},
      // FOLDERID_ProgramFilesX64 {6D809377-6AF0-444B-8957-A3773F02200E}
      {0x6D809377u, 0x6AF0, 0x444B, {0x89,0x57,0xA3,0x77,0x3F,0x02,0x20,0x0E}, "C:\\Program Files"},
      // FOLDERID_Windows {F38BF404-1D43-42F2-9305-67DE0B28FC23}
      {0xF38BF404u, 0x1D43, 0x42F2, {0x93,0x05,0x67,0xDE,0x0B,0x28,0xFC,0x23}, "C:\\Windows"},
      // FOLDERID_System {1AC14E77-02E7-4E5D-B744-2EB1AE5198B7}
      {0x1AC14E77u, 0x02E7, 0x4E5D, {0xB7,0x44,0x2E,0xB1,0xAE,0x51,0x98,0xB7}, "C:\\Windows\\System32"},
      // FOLDERID_Fonts {FD228CB7-AE11-4AE3-864C-16F3910AB8FE}
      {0xFD228CB7u, 0xAE11, 0x4AE3, {0x86,0x4C,0x16,0xF3,0x91,0x0A,0xB8,0xFE}, "C:\\Windows\\Fonts"},
      // FOLDERID_SystemX86 {D65231B0-B2F1-4857-A4CE-A8E7C6EA7D27}
      {0xD65231B0u, 0xB2F1, 0x4857, {0xA4,0xCE,0xA8,0xE7,0xC6,0xEA,0x7D,0x27}, "C:\\Windows\\SysWOW64"},
      // FOLDERID_ProgramFilesCommon {F7F1ED05-9F6D-47A2-AAAE-29D317C6F066}
      {0xF7F1ED05u, 0x9F6D, 0x47A2, {0xAA,0xAE,0x29,0xD3,0x17,0xC6,0xF0,0x66}, "C:\\Program Files\\Common Files"},
      // FOLDERID_ProgramFilesCommonX86 {DE974D24-D9C6-4D3E-BF91-F4455120B917}
      {0xDE974D24u, 0xD9C6, 0x4D3E, {0xBF,0x91,0xF4,0x45,0x51,0x20,0xB9,0x17}, "C:\\Program Files (x86)\\Common Files"},
      // FOLDERID_ProgramFilesCommonX64 {6365D5A7-0F0D-45E5-87F6-0DA56B6A4F7D}
      {0x6365D5A7u, 0x0F0D, 0x45E5, {0x87,0xF6,0x0D,0xA5,0x6B,0x6A,0x4F,0x7D}, "C:\\Program Files\\Common Files"},
      // FOLDERID_PublicDocuments {ED4824AF-DCE4-45A8-81E2-FC7965083634}
      {0xED4824AFu, 0xDCE4, 0x45A8, {0x81,0xE2,0xFC,0x79,0x65,0x08,0x36,0x34}, "C:\\Users\\Public\\Documents"},
      // FOLDERID_PublicPictures {B6EBFB86-6907-413C-9AF7-4FC2ABF07CC5}
      {0xB6EBFB86u, 0x6907, 0x413C, {0x9A,0xF7,0x4F,0xC2,0xAB,0xF0,0x7C,0xC5}, "C:\\Users\\Public\\Pictures"},
      // FOLDERID_PublicMusic {3214FAB5-9757-4298-BB61-92A9DEAA44FF}
      {0x3214FAB5u, 0x9757, 0x4298, {0xBB,0x61,0x92,0xA9,0xDE,0xAA,0x44,0xFF}, "C:\\Users\\Public\\Music"},
      // FOLDERID_PublicVideos {2400183A-6185-49FB-A2D8-4A392A602BA3}
      {0x2400183Au, 0x6185, 0x49FB, {0xA2,0xD8,0x4A,0x39,0x2A,0x60,0x2B,0xA3}, "C:\\Users\\Public\\Videos"},
      // FOLDERID_PublicDesktop {C4AA340D-F20F-4863-AFEF-F87EF2E6BA25}
      {0xC4AA340Du, 0xF20F, 0x4863, {0xAF,0xEF,0xF8,0x7E,0xF2,0xE6,0xBA,0x25}, "C:\\Users\\Public\\Desktop"},
      // FOLDERID_PublicDownloads {3D644C9B-1FB8-4F30-9B45-F670235F79C0}
      {0x3D644C9Bu, 0x1FB8, 0x4F30, {0x9B,0x45,0xF6,0x70,0x23,0x5F,0x79,0xC0}, "C:\\Users\\Public\\Downloads"},
      // FOLDERID_StartMenu {625B53C3-AB48-4EC1-BA1F-A1EF4146FC19}
      {0x625B53C3u, 0xAB48, 0x4EC1, {0xBA,0x1F,0xA1,0xEF,0x41,0x46,0xFC,0x19}, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu"},
      // FOLDERID_Programs {A77F5D77-2E2B-44C3-A6A2-ABA601054A51}
      {0xA77F5D77u, 0x2E2B, 0x44C3, {0xA6,0xA2,0xAB,0xA6,0x01,0x05,0x4A,0x51}, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs"},
      // FOLDERID_Startup {B97D20BB-F46A-4C97-BA10-5E3608430854}
      {0xB97D20BBu, 0xF46A, 0x4C97, {0xBA,0x10,0x5E,0x36,0x08,0x43,0x08,0x54}, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs\\Startup"},
      // FOLDERID_Recent {AE50C081-EBD2-438A-8655-8A092E34987A}
      {0xAE50C081u, 0xEBD2, 0x438A, {0x86,0x55,0x8A,0x09,0x2E,0x34,0x98,0x7A}, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Recent"},
      // FOLDERID_SendTo {8983036C-27C0-404B-8F08-102D10DCFD74}
      {0x8983036Cu, 0x27C0, 0x404B, {0x8F,0x08,0x10,0x2D,0x10,0xDC,0xFD,0x74}, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\SendTo"},
      // FOLDERID_Templates {A63293E8-664E-48DB-A079-DF759E0509F7}
      {0xA63293E8u, 0x664E, 0x48DB, {0xA0,0x79,0xDF,0x75,0x9E,0x05,0x09,0xF7}, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Templates"},
      // FOLDERID_Favorites {1777F761-68AD-4D8A-87BD-30B759FA33DD}
      {0x1777F761u, 0x68AD, 0x4D8A, {0x87,0xBD,0x30,0xB7,0x59,0xFA,0x33,0xDD}, "C:\\users\\player\\Favorites"},
      // FOLDERID_History {D9DC8A3B-B784-432E-A781-5A1130A75963}
      {0xD9DC8A3Bu, 0xB784, 0x432E, {0xA7,0x81,0x5A,0x11,0x30,0xA7,0x59,0x63}, "C:\\users\\player\\AppData\\Local\\Microsoft\\Windows\\History"},
      // FOLDERID_InternetCache {352481E8-33BE-4251-BA85-6007CAEDCF9D}
      {0x352481E8u, 0x33BE, 0x4251, {0xBA,0x85,0x60,0x07,0xCA,0xED,0xCF,0x9D}, "C:\\users\\player\\AppData\\Local\\Microsoft\\Windows\\INetCache"},
      // FOLDERID_Cookies {2B0F765D-C0E9-4171-908E-08A611B84FF6}
      {0x2B0F765Du, 0xC0E9, 0x4171, {0x90,0x8E,0x08,0xA6,0x11,0xB8,0x4F,0xF6}, "C:\\users\\player\\AppData\\Local\\Microsoft\\Windows\\INetCookies"},
      // FOLDERID_AdminTools {724EF170-A42D-4FEF-9F26-B60E846FBA4F}
      {0x724EF170u, 0xA42D, 0x4FEF, {0x9F,0x26,0xB6,0x0E,0x84,0x6F,0xBA,0x4F}, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs\\Administrative Tools"},
      // FOLDERID_CommonStartMenu {A4115719-D62E-491D-AA7C-E74B8BE3B067}
      {0xA4115719u, 0xD62E, 0x491D, {0xAA,0x7C,0xE7,0x4B,0x8B,0xE3,0xB0,0x67}, "C:\\ProgramData\\Microsoft\\Windows\\Start Menu"},
      // FOLDERID_CommonPrograms {0139D44E-6AFE-49F2-8690-3DAFCAE6FFB8}
      {0x0139D44Eu, 0x6AFE, 0x49F2, {0x86,0x90,0x3D,0xAF,0xCA,0xE6,0xFF,0xB8}, "C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs"},
      // FOLDERID_CommonStartup {82A5EA35-D9CD-47C5-9629-E15D2F714E6E}
      {0x82A5EA35u, 0xD9CD, 0x47C5, {0x96,0x29,0xE1,0x5D,0x2F,0x71,0x4E,0x6E}, "C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs\\Startup"},
      // FOLDERID_CommonAdminTools {D0384E7D-BAC3-4797-8F14-CBA229B392B5}
      {0xD0384E7Du, 0xBAC3, 0x4797, {0x8F,0x14,0xCB,0xA2,0x29,0xB3,0x92,0xB5}, "C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs\\Administrative Tools"},
      // FOLDERID_CommonTemplates {B94237E7-57AC-4347-9151-B08C6C32D1F7}
      {0xB94237E7u, 0x57AC, 0x4347, {0x91,0x51,0xB0,0x8C,0x6C,0x32,0xD1,0xF7}, "C:\\ProgramData\\Microsoft\\Windows\\Templates"},
      // FOLDERID_NetHood {C5ABBF53-E17F-4121-8900-86626FC2C973}
      {0xC5ABBF53u, 0xE17F, 0x4121, {0x89,0x00,0x86,0x62,0x6F,0xC2,0xC9,0x73}, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Network Shortcuts"},
      // FOLDERID_PrintHood {9274BD8D-CFD1-41C3-B35E-B13F55A758F4}
      {0x9274BD8Du, 0xCFD1, 0x41C3, {0xB3,0x5E,0xB1,0x3F,0x55,0xA7,0x58,0xF4}, "C:\\users\\player\\AppData\\Roaming\\Microsoft\\Windows\\Printer Shortcuts"},
      // FOLDERID_UserProfiles {0762D272-C50A-4BB0-A382-697DCD729B80}
      {0x0762D272u, 0xC50A, 0x4BB0, {0xA3,0x82,0x69,0x7D,0xCD,0x72,0x9B,0x80}, "C:\\Users"},
      // FOLDERID_Contacts {56784854-C6CB-462B-8169-88E350ACB882}
      {0x56784854u, 0xC6CB, 0x462B, {0x81,0x69,0x88,0xE3,0x50,0xAC,0xB8,0x82}, "C:\\users\\player\\Contacts"},
      // FOLDERID_Links {BFB9D5E0-C6A9-404C-B2B2-AE6DB6AF4968}
      {0xBFB9D5E0u, 0xC6A9, 0x404C, {0xB2,0xB2,0xAE,0x6D,0xB6,0xAF,0x49,0x68}, "C:\\users\\player\\Links"},
      // FOLDERID_CDBurning {9E52AB10-F80D-49DF-ACB8-4330F5687855}
      {0x9E52AB10u, 0xF80D, 0x49DF, {0xAC,0xB8,0x43,0x30,0xF5,0x68,0x78,0x55}, "C:\\users\\player\\AppData\\Local\\Microsoft\\Windows\\Burn\\Burn"},
  };
  u32 a; u16 b, c;
  memcpy(&a, g, 4);
  memcpy(&b, g + 4, 2);
  memcpy(&c, g + 6, 2);
  for (const entry& e : table) {
    if (a == e.a && b == e.b && c == e.c && memcmp(g + 8, e.d, 8) == 0) {
      snprintf(out, cap, "%s", e.path);
      return 0;
    }
  }
  // Unknown/virtual FOLDERID (incl. SkyDrive/OneDrive: no such folder
  // on console): caller logs the full GUID and E_FAILs. Never invent.
  return 1;
}

int TRT_GUEST_ABI shell_SHGetKnownFolderPath(const u8* rfid, u32 flags,
                                             void* token, u16** path_out) {
  (void)token;
  if (!path_out) return E_INVALIDARG_;
  *path_out = nullptr;
  if (!rfid) return E_INVALIDARG_;
  char p8[k_max_path];
  if (knownfolder_path(rfid, p8, sizeof(p8)) != 0) {
    char guid[64];
    char line[160];
    guid8 id;
    memcpy(&id, rfid, sizeof(id));
    snprintf(guid, sizeof(guid),
             "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", id.a,
             id.b, id.c, rfid[8], rfid[9], rfid[10], rfid[11], rfid[12],
             rfid[13], rfid[14], rfid[15]);
    snprintf(line, sizeof(line),
             "shell: SHGetKnownFolderPath %s -> E_FAIL (no mapping)",
             guid);
    log_line(line);
    { char st_line[160]; snprintf(st_line, sizeof(st_line), "strtrace: SHGetKnownFolderPath -> guid=%s path=NULL (E_FAIL)", guid); log_line(st_line); }
    return E_FAIL_;
  }
  // KF_FLAG_CREATE 0x8000 forces creation; KF_FLAG_DEFAULT_PATH 0x400
  // is a default-path query (no creation without CREATE).
  if (should_create_folder(p8, (flags & 0x8000u) != 0,
                           (flags & 0x0400u) != 0))
    ensure_dir(p8);
  const u32 len = (u32)strlen(p8);
  // The guest frees this pointer with CoTaskMemFree (documented contract), so
  // it must come from the CoTaskMem heap. A plain malloc here aborted the
  // process inside CoTaskMemFree ("munmap_chunk(): invalid pointer") the moment
  // a game released the path — RACCOIN hit exactly that on its second
  // SHGetKnownFolderPath call.
  u16* buf = (u16*)trt_cotask_alloc((u32)(((size_t)len + 1) * sizeof(u16)));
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

// ---- R9 slice 2: ShellExecute routing -------------------------------------
// No Explorer/browser/association registry exists on console, so this is
// NOT a general shell: it routes exactly one thing honestly -- a local
// .exe/.com target (directly, or via a .lnk) with verb NULL/"open" --
// through the SAME CreateProcessW policy as kernel32 (crash-helper
// signaled handle, offline spawn/chainload hooks, console
// ERROR_ACCESS_DENIED named). Success is returned ONLY when that policy
// actually spawned/signaled. Everything else fails with the real
// SE_ERR_* code and a named log line; nothing is faked as launched:
//   URL scheme (http/https/mailto/steam:/...)  SE_ERR_NOASSOC (31)
//   folder / "explore" / document file         SE_ERR_NOASSOC (31)
//   .bat/.cmd/.msi/script (no interpreter)     SE_ERR_NOASSOC (31)
//   "runas" (no elevation on console)          SE_ERR_ACCESSDENIED (5)
//   missing target                             SE_ERR_FNF (2)
//   exe present but console denies child       SE_ERR_ACCESSDENIED (5)
// ShellExecuteEx additionally sets last-error (ERROR_NO_ASSOCIATION
// 1155 / ERROR_FILE_NOT_FOUND 2 / ERROR_ACCESS_DENIED 5 /
// ERROR_INVALID_PARAMETER 87) and hInstApp to the SE_ERR_* value, and
// returns hProcess only under SEE_MASK_NOCLOSEPROCESS.
extern "C" {
int TRT_GUEST_ABI trt_CreateProcessW(const u16* app, u16* cmdline,
                                     void* proc_attr, void* thread_attr,
                                     int inherit, u32 flags, void* env,
                                     const u16* dir, const void* startup,
                                     void* info_out);
void TRT_GUEST_ABI trt_SetLastError(u32 err);
int TRT_GUEST_ABI trt_CloseHandle(void* h);
}

namespace {

constexpr u32 kSeErrFnf = 2;            // SE_ERR_FNF
constexpr u32 kSeErrAccessDenied = 5;   // SE_ERR_ACCESSDENIED
constexpr u32 kSeErrNoAssoc = 31;       // SE_ERR_NOASSOC
constexpr u32 kErrNoAssociation = 1155; // ERROR_NO_ASSOCIATION
constexpr u32 kSeeMaskNoCloseProcess = 0x00000040u;
constexpr u32 kSeeMaskInvokeIdList = 0x0000000Cu;

std::string se_utf8(const u16* w) {
  if (!w) return {};
  size_t n = 0;
  while (w[n]) ++n;
  std::string out(n * 3 + 4, '\0');
  if (trt_utf16_to_utf8(w, &out[0], out.size()) != 0) return {};
  out.resize(strlen(out.c_str()));
  return out;
}
std::string se_lower(std::string v) {
  for (char& c : v)
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
  return v;
}
std::u16string se_widen(const std::string& v) {
  std::vector<u16> buf(v.size() + 1);
  utf8_to_utf16(v.c_str(), buf.data(), (u32)buf.size());
  return std::u16string((const char16_t*)buf.data());
}
// existence through the VFS only; also reports directory-ness
bool se_stat(const std::u16string& guest, bool* is_dir) {
  char host[1024];
  if (trt_vfs_resolve_utf16((const u16*)guest.c_str(), host,
                            sizeof(host)) != 0)
    return false;
#ifdef _WIN32
  struct _stat st;
  if (_stat(host, &st) != 0) return false;
  if (is_dir) *is_dir = (st.st_mode & _S_IFDIR) != 0;
#else
  struct stat st;
  if (stat(host, &st) != 0) return false;
  if (is_dir) *is_dir = S_ISDIR(st.st_mode);
#endif
  return true;
}
std::string se_extension(const std::string& path) {
  const size_t slash = path.find_last_of("\\/");
  const size_t dot = path.find_last_of('.');
  if (dot == std::string::npos ||
      (slash != std::string::npos && dot < slash))
    return {};
  return se_lower(path.substr(dot));
}
std::string se_basename_lower(const std::string& path) {
  const size_t slash = path.find_last_of("\\/");
  return se_lower(slash == std::string::npos ? path
                                             : path.substr(slash + 1));
}
// crash helpers are skipped by CreateProcess policy even when the helper
// binary is absent from the VFS, so a missing one must still delegate
// (mirror of is_crash_helper_exe in bridge_kernel32.cpp -- keep in sync;
// the delegate call itself is the authority, this only gates the
// missing-file pre-check).
bool se_is_crash_helper(const std::string& base) {
  static const char* k_helpers[] = {
      "unitycrashhandler64.exe", "unitycrashhandler32.exe",
      "unitycrashhandler.exe",   "crashpad_handler.exe",
      "crashreportclient.exe",   "crashreporter.exe",
      "crashsender.exe",         "crashsender1402.exe",
      "bugsplat.exe",            "bugsplat64.exe",
      "werfault.exe",            "wermgr.exe",
      "breakpad_handler.exe",    "sentry_crashpad.exe",
      "bssndrpt.exe",            "bssndrpt64.exe",
      "conhost.exe",             "dxsetup.exe",
      "ueprereqsetup_x64.exe",   "vc_redist.x64.exe",
      "vc_redist.x86.exe",       "epicwebhelper.exe",
      "steamwebhelper.exe",      "cefprocess.exe",
  };
  for (const char* h : k_helpers)
    if (base == h) return true;
  return false;
}

struct se_outcome {
  u32 se_err = kSeErrNoAssoc;  // SE_ERR_* on failure
  u32 win_err = kErrNoAssociation;
  void* hprocess = nullptr;    // valid only on success
  bool ok = false;
};

se_outcome se_fail(const char* api, const std::string& verb,
                   const std::string& file, u32 se_err, u32 win_err,
                   const char* why) {
  char line[512];
  snprintf(line, sizeof(line),
           "shell: %s verb=%s file='%.160s' -> SE_ERR %u (%s; nothing "
           "launched)",
           api, verb.empty() ? "(null)" : verb.c_str(), file.c_str(),
           se_err, why);
  log_line(line);
  se_outcome o;
  o.se_err = se_err;
  o.win_err = win_err;
  return o;
}

// The one launch path: delegate to CreateProcessW policy verbatim.
se_outcome se_spawn(const char* api, const std::u16string& file,
                    const std::u16string& params,
                    const std::u16string& dir, int show) {
  (void)show;  // no window station choice to honour; policy decides
  std::u16string cmd = u"\"" + file + u"\"";
  if (!params.empty()) cmd += u" " + params;
  std::vector<u16> cmd_buf(cmd.begin(), cmd.end());
  cmd_buf.push_back(0);
  u8 startup[104] = {};
  u64 pi[3] = {};  // PROCESS_INFORMATION: hProcess, hThread, pid/tid
  const int spawned = trt_CreateProcessW(
      (const u16*)file.c_str(), cmd_buf.data(), nullptr, nullptr, 0, 0,
      nullptr, dir.empty() ? nullptr : (const u16*)dir.c_str(), startup,
      pi);
  const std::string file8 = se_utf8((const u16*)file.c_str());
  if (!spawned) {
    // CreateProcessW already logged the named denial (console blocks
    // child processes / hook fork failure) and set last-error.
    return se_fail(api, "open", file8, kSeErrAccessDenied, 5,
                   "CreateProcess policy denied the child");
  }
  char line[384];
  snprintf(line, sizeof(line),
           "shell: %s file='%.200s' -> launched via CreateProcess policy "
           "(hProcess=%p)",
           api, file8.c_str(), (void*)(uintptr_t)pi[0]);
  log_line(line);
  se_outcome o;
  o.ok = true;
  o.se_err = 0;
  o.win_err = 0;
  o.hprocess = (void*)(uintptr_t)pi[0];
  return o;
}

se_outcome se_route(const char* api, const std::string& verb_in,
                    const std::u16string& file_in,
                    const std::u16string& params_in,
                    const std::u16string& dir_in, int show, int depth) {
  const std::string verb = se_lower(verb_in);
  std::u16string file = file_in;
  // strip one pair of surrounding quotes / spaces some callers add
  while (!file.empty() && (file.front() == u' ' || file.front() == u'"'))
    file.erase(file.begin());
  while (!file.empty() && (file.back() == u' ' || file.back() == u'"'))
    file.pop_back();
  const std::string file8 = se_utf8((const u16*)file.c_str());

  if (file.empty())
    return se_fail(api, verb, file8, kSeErrFnf, 2, "empty lpFile");
  if (verb == "runas")
    return se_fail(api, verb, file8, kSeErrAccessDenied, 5,
                   "no elevation (runas) on console");
  if (!verb.empty() && verb != "open")
    return se_fail(api, verb, file8, kSeErrNoAssoc, kErrNoAssociation,
                   "verb has no shell handler on console");

  // URL / protocol scheme: "steam:...", "https://...", "mailto:..." --
  // a drive path has its colon at index 1 followed by a separator.
  {
    const size_t colon = file8.find(':');
    const size_t slash = file8.find_first_of("\\/");
    if (colon != std::string::npos && colon >= 2 &&
        (slash == std::string::npos || colon < slash))
      return se_fail(api, verb, file8, kSeErrNoAssoc, kErrNoAssociation,
                     "URL/protocol has no handler (no browser on console)");
    if (file8.rfind("::{", 0) == 0)
      return se_fail(api, verb, file8, kSeErrNoAssoc, kErrNoAssociation,
                     "shell namespace item has no handler on console");
  }

  const std::string ext = se_extension(file8);
  const bool bare = file8.find_first_of("\\/") == std::string::npos &&
                    !(file8.size() >= 2 && file8[1] == ':');

  // Resolve candidates for the existence check: as given, under
  // lpDirectory, and (bare names) System32/Windows like the real shell.
  std::vector<std::u16string> candidates{file};
  if (!dir_in.empty() && bare) {
    std::u16string d = dir_in;
    if (d.back() != u'\\' && d.back() != u'/') d += u'\\';
    candidates.push_back(d + file);
  }
  if (bare && ext.empty()) {
    candidates.push_back(u"C:\\Windows\\System32\\" + file + u".exe");
    candidates.push_back(u"C:\\Windows\\" + file + u".exe");
  } else if (bare) {
    candidates.push_back(u"C:\\Windows\\System32\\" + file);
    candidates.push_back(u"C:\\Windows\\" + file);
  }
  std::u16string found;
  bool found_is_dir = false;
  for (const auto& c : candidates) {
    bool is_dir = false;
    if (se_stat(c, &is_dir)) {
      found = c;
      found_is_dir = is_dir;
      break;
    }
  }
  const std::string found8 =
      found.empty() ? file8 : se_utf8((const u16*)found.c_str());
  const std::string found_ext = se_extension(found8);

  if (found_is_dir)
    return se_fail(api, verb, file8, kSeErrNoAssoc, kErrNoAssociation,
                   "folder open has no explorer on console");

  if (found_ext == ".lnk" && !found.empty()) {
    if (depth > 0)
      return se_fail(api, verb, file8, kSeErrNoAssoc, kErrNoAssociation,
                     "shortcut-to-shortcut chain not followed");
    trt_shelllink link;
    if (!trt_shelllink_load((const u16*)found.c_str(), &link))
      return se_fail(api, verb, file8, kSeErrNoAssoc, kErrNoAssociation,
                     "unparseable .lnk");
    const std::u16string target =
        trt_shelllink_launch_target(link, found);
    if (target.empty())
      return se_fail(api, verb, file8, kSeErrNoAssoc, kErrNoAssociation,
                     ".lnk carries no filesystem target (IDList-only)");
    std::u16string params = link.arguments;
    if (!params_in.empty()) {
      if (!params.empty()) params += u' ';
      params += params_in;
    }
    const std::u16string dir =
        !dir_in.empty() ? dir_in : link.working_dir;
    char line[384];
    snprintf(line, sizeof(line),
             "shell: %s .lnk '%.120s' -> target '%.160s'",
             api, file8.c_str(),
             se_utf8((const u16*)target.c_str()).c_str());
    log_line(line);
    return se_route(api, verb, target, params, dir, show, depth + 1);
  }

  if (found_ext == ".exe" || found_ext == ".com" ||
      (found.empty() && (ext == ".exe" || ext == ".com"))) {
    if (found.empty() && !se_is_crash_helper(se_basename_lower(file8)))
      return se_fail(api, verb, file8, kSeErrFnf, 2,
                     "executable not found in VFS");
    return se_spawn(api, found.empty() ? file : found, params_in, dir_in,
                    show);
  }
  if (found.empty())
    return se_fail(api, verb, file8, kSeErrFnf, 2,
                   "target not found in VFS");
  if (found_ext == ".bat" || found_ext == ".cmd" || found_ext == ".msi" ||
      found_ext == ".ps1" || found_ext == ".vbs" || found_ext == ".js" ||
      found_ext == ".scr")
    return se_fail(api, verb, file8, kSeErrNoAssoc, kErrNoAssociation,
                   "script/installer has no interpreter on console");
  return se_fail(api, verb, file8, kSeErrNoAssoc, kErrNoAssociation,
                 "no file association on console");
}

struct se_info {
  u32 cb_size;
  u32 f_mask;
  void* hwnd;
  const void* verb;
  const void* file;
  const void* params;
  const void* dir;
  i32 show;
  u32 pad;
  void* h_inst_app;
  const void* id_list;
  const void* class_name;
  void* hkey_class;
  u32 hot_key;
  u32 pad2;
  void* h_icon;
  void* h_process;
};
static_assert(sizeof(se_info) == 112, "SHELLEXECUTEINFO PE64 layout");

int se_execute_ex(const char* api, se_info* info, bool ansi) {
  if (!info || info->cb_size < sizeof(se_info)) {
    char line[160];
    snprintf(line, sizeof(line),
             "shell: %s -> FALSE ERROR_INVALID_PARAMETER (cbSize=%u, "
             "want %u; nothing launched)",
             api, info ? info->cb_size : 0u, (u32)sizeof(se_info));
    log_line(line);
    trt_SetLastError(87);
    return 0;
  }
  info->h_process = nullptr;
  auto widen = [&](const void* p) -> std::u16string {
    if (!p) return {};
    if (!ansi) return std::u16string((const char16_t*)p);
    return se_widen((const char*)p);
  };
  se_outcome o;
  if ((info->f_mask & kSeeMaskInvokeIdList) && !info->file) {
    o = se_fail(api, se_utf8((const u16*)widen(info->verb).c_str()), "",
                kSeErrNoAssoc, kErrNoAssociation,
                "SEE_MASK_INVOKEIDLIST PIDL launch unsupported");
  } else {
    o = se_route(api, se_utf8((const u16*)widen(info->verb).c_str()),
                 widen(info->file), widen(info->params), widen(info->dir),
                 info->show, 0);
  }
  info->h_inst_app = (void*)(uintptr_t)(o.ok ? 33u : o.se_err);
  if (!o.ok) {
    trt_SetLastError(o.win_err);
    return 0;
  }
  if (info->f_mask & kSeeMaskNoCloseProcess) {
    info->h_process = o.hprocess;
  } else if (o.hprocess) {
    trt_CloseHandle(o.hprocess);
  }
  return 1;
}

}  // namespace

int TRT_GUEST_ABI shell_ShellExecuteExW(void* info) {
  return se_execute_ex("ShellExecuteExW", (se_info*)info, false);
}

int TRT_GUEST_ABI shell_ShellExecuteExA(void* info) {
  return se_execute_ex("ShellExecuteExA", (se_info*)info, true);
}

void* TRT_GUEST_ABI shell_ShellExecuteW(void* hwnd, const u16* verb,
                                        const u16* file, const u16* args,
                                        const u16* dir, int show) {
  (void)hwnd;
  const se_outcome o = se_route(
      "ShellExecuteW", se_utf8(verb),
      file ? std::u16string((const char16_t*)file) : std::u16string(),
      args ? std::u16string((const char16_t*)args) : std::u16string(),
      dir ? std::u16string((const char16_t*)dir) : std::u16string(), show,
      0);
  if (!o.ok) {
    trt_SetLastError(o.win_err);
    return (void*)(uintptr_t)o.se_err;
  }
  if (o.hprocess) trt_CloseHandle(o.hprocess);
  return (void*)(uintptr_t)33;  // > 32: launched (policy spawned/signaled)
}

void* TRT_GUEST_ABI shell_ShellExecuteA(void* hwnd, const char* verb,
                                        const char* file, const char* args,
                                        const char* dir, int show) {
  (void)hwnd;
  const se_outcome o =
      se_route("ShellExecuteA", verb ? verb : "",
               file ? se_widen(file) : std::u16string(),
               args ? se_widen(args) : std::u16string(),
               dir ? se_widen(dir) : std::u16string(), show, 0);
  if (!o.ok) {
    trt_SetLastError(o.win_err);
    return (void*)(uintptr_t)o.se_err;
  }
  if (o.hprocess) trt_CloseHandle(o.hprocess);
  return (void*)(uintptr_t)33;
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

// ---- SHFileOperationA/W: real VFS copy/move/delete/rename (R9 slice 1) --
// UnityPlayer imports this; the old body returned undocumented 0xDE7A.
// Semantics (shellapi.h / Wine shlfileop):
//   wFunc FO_MOVE=1 FO_COPY=2 FO_DELETE=3 FO_RENAME=4. pFrom/pTo are
//   double-NUL-terminated multi-string lists. Without
//   FOF_MULTIDESTFILES, pTo is the single destination (a directory for
//   multiple sources / an existing directory; a new name for one file
//   or one directory). With it, sources pair 1:1 with destinations.
//   Wildcards (* ? in the final component) expand by enumerating the
//   source directory in the VFS. Directories recurse (FOF_NORECURSION
//   limits to the top level). FOF_RENAMEONCOLLISION renames the
//   destination to "Copy of <name>", "Copy (2) of <name>", ... and
//   FOF_WANTMAPPINGHANDLE reports those renames in hNameMappings
//   (SHNAMEMAPPING array, NULL-terminated; SHFreeNameMappings frees).
//   There is no recycle bin and no confirmation UI on console:
//   FOF_ALLOWUNDO on FO_DELETE without FOF_NOCONFIRMATION fails named
//   DE_OPCANCELLED (we will not pretend undo exists or silently make
//   the delete permanent); with NOCONFIRMATION it proceeds as a
//   permanent delete and logs that undo is unavailable. Other
//   confirmations (overwrite, create destination dir, delete) proceed
//   and log, because the operation itself is what the caller asked
//   for and there is no user surface to ask on.
//   Return 0 only on full success; otherwise a documented DE_* or
//   Win32 error code, fAnyOperationsAborted=TRUE, and the items that
//   could be processed still are. All guest paths resolve through
//   trt_vfs_resolve_utf16; UNC paths and unmounted drives are refused
//   named, and the VFS clamps ".." at the drive root, so nothing here
//   can touch a host path outside the VFS mapping. Drive roots
//   themselves are never deleted/moved (DE_ROOTDIR).
namespace fileop {

constexpr u32 FO_MOVE_ = 1, FO_COPY_ = 2, FO_DELETE_ = 3, FO_RENAME_ = 4;
constexpr u16 FOF_MULTIDESTFILES_ = 0x0001, FOF_RENAMEONCOLLISION_ = 0x0008,
              FOF_NOCONFIRMATION_ = 0x0010, FOF_WANTMAPPINGHANDLE_ = 0x0020,
              FOF_ALLOWUNDO_ = 0x0040, FOF_FILESONLY_ = 0x0080,
              FOF_NORECURSION_ = 0x1000;
// Documented SHFileOperation return codes (shellapi DE_*).
constexpr int DE_SAMEFILE_ = 0x71, DE_MANYSRC1DEST_ = 0x72,
              DE_ROOTDIR_ = 0x74, DE_OPCANCELLED_ = 0x75,
              DE_DESTSUBTREE_ = 0x76,
              DE_MANYDEST_ = 0x7A, DE_INVALIDFILES_ = 0x7C,
              DE_FLDDESTISFILE_ = 0x7E, DE_FILEDESTISFLD_ = 0x80,
              DE_UNKNOWN_ERROR_ = 0x402;
constexpr int ERR_FILE_NOT_FOUND_ = 2, ERR_PATH_NOT_FOUND_ = 3,
              ERR_ACCESS_DENIED_ = 5, ERR_INVALID_PARAMETER_ = 87,
              ERR_ALREADY_EXISTS_ = 183;

struct ctx {
  u16 flags = 0;
  bool aborted = false;
  int first_error = 0;
  int done = 0;
  // (requested guest dest, actual guest dest) for collision renames
  std::vector<std::pair<std::string, std::string>> mappings;
  void fail(int code, const char* what, const std::string& guest) {
    aborted = true;
    if (!first_error) first_error = code;
    char line[320];
    snprintf(line, sizeof(line), "shell: SHFileOperation %s '%s' -> %d",
             what, guest.c_str(), code);
    log_line(line);
  }
};

bool is_sep(char c) { return c == '\\' || c == '/'; }

std::string strip_trailing_seps(std::string p) {
  while (p.size() > 3 && is_sep(p.back())) p.pop_back();
  return p;
}

std::string guest_basename(const std::string& p) {
  const std::string t = strip_trailing_seps(p);
  const size_t pos = t.find_last_of("\\/");
  return pos == std::string::npos ? t : t.substr(pos + 1);
}

std::string guest_parent(const std::string& p) {
  const std::string t = strip_trailing_seps(p);
  const size_t pos = t.find_last_of("\\/");
  if (pos == std::string::npos) return "";
  if (pos == 2 && t.size() > 2 && t[1] == ':') return t.substr(0, 3);
  return t.substr(0, pos);
}

std::string join_guest(const std::string& dir, const std::string& name) {
  if (dir.empty()) return name;
  if (is_sep(dir.back())) return dir + name;
  return dir + "\\" + name;
}

bool is_drive_root(const std::string& p) {
  std::string t = p;
  while (t.size() > 2 && is_sep(t.back())) t.pop_back();
  return t.size() == 2 && t[1] == ':' &&
         ((t[0] >= 'a' && t[0] <= 'z') || (t[0] >= 'A' && t[0] <= 'Z'));
}

bool has_wildcard(const std::string& p) {
  const std::string base = guest_basename(p);
  return base.find('*') != std::string::npos ||
         base.find('?') != std::string::npos;
}

char lower_ascii(char c) {
  return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

bool wildcard_match(const char* pat, const char* name) {
  // DOS glob: * = any run, ? = one char, ASCII case-insensitive.
  // "*.*" and "foo.*" also match extensionless names (DOS rule).
  const size_t plen = strlen(pat);
  if (plen >= 2 && pat[plen - 2] == '.' && pat[plen - 1] == '*' &&
      strchr(name, '.') == nullptr) {
    std::string shorter(pat, plen - 2);
    if (wildcard_match(shorter.c_str(), name)) return true;
  }
  const char* star = nullptr;
  const char* retry = nullptr;
  while (*name) {
    if (*pat == '?') {
      ++pat; ++name;
    } else if (*pat == '*') {
      star = pat++;
      retry = name;
    } else if (lower_ascii(*pat) == lower_ascii(*name)) {
      ++pat; ++name;
    } else if (star) {
      pat = star + 1;
      name = ++retry;
    } else {
      return false;
    }
  }
  while (*pat == '*') ++pat;
  return *pat == 0;
}

// utf8 -> utf16 (proper decode; the byte-wise utf8_to_utf16 above is
// only safe for the ASCII folder paths it was written for).
std::vector<u16> utf8_to_utf16_str(const std::string& in) {
  std::vector<u16> out;
  size_t i = 0;
  while (i < in.size()) {
    const u8 c = (u8)in[i];
    u32 cp = 0;
    size_t n = 0;
    if (c < 0x80) { cp = c; n = 1; }
    else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; n = 2; }
    else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; n = 3; }
    else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; n = 4; }
    if (n == 0 || i + n > in.size()) { cp = 0xFFFD; n = 1; }
    else {
      for (size_t k = 1; k < n; ++k) {
        const u8 cc = (u8)in[i + k];
        if ((cc & 0xC0) != 0x80) { cp = 0xFFFD; n = 1; break; }
        cp = (cp << 6) | (cc & 0x3F);
      }
    }
    i += n;
    if (cp >= 0x10000) {
      cp -= 0x10000;
      out.push_back((u16)(0xD800 + (cp >> 10)));
      out.push_back((u16)(0xDC00 + (cp & 0x3FF)));
    } else {
      out.push_back((u16)cp);
    }
  }
  out.push_back(0);
  return out;
}

// Guest path -> host path through the VFS. Refuses UNC (no network
// shares exist) and anything the VFS cannot resolve (unmounted drive).
bool resolve_guest(const std::string& guest, std::string& host) {
  if (guest.empty()) return false;
  if (guest.size() >= 2 && is_sep(guest[0]) && is_sep(guest[1]) &&
      !(guest.size() >= 4 && (guest[2] == '?' || guest[2] == '.') &&
        is_sep(guest[3]))) {
    return false;  // UNC \\server\share: refused, named by caller
  }
  const std::vector<u16> wide = utf8_to_utf16_str(guest);
  char buf[1024];
  if (trt_vfs_resolve_utf16(wide.data(), buf, sizeof(buf)) != 0)
    return false;
  host = buf;
  return true;
}

bool host_stat(const std::string& host, bool* is_dir) {
#ifdef _WIN32
  struct _stat st;
  if (_stat(host.c_str(), &st) != 0) return false;
  *is_dir = (st.st_mode & _S_IFDIR) != 0;
#else
  struct stat st;
  if (lstat(host.c_str(), &st) != 0) return false;
  *is_dir = S_ISDIR(st.st_mode);
#endif
  return true;
}

bool host_list_dir(const std::string& host, std::vector<std::string>& names) {
#ifdef _WIN32
  std::string pat = host;
  if (!pat.empty() && !is_sep(pat.back())) pat += '\\';
  pat += '*';
  struct _finddata_t fd;
  const intptr_t h = _findfirst(pat.c_str(), &fd);
  if (h == -1) return false;
  do {
    if (strcmp(fd.name, ".") != 0 && strcmp(fd.name, "..") != 0)
      names.push_back(fd.name);
  } while (_findnext(h, &fd) == 0);
  _findclose(h);
  return true;
#else
  DIR* d = opendir(host.c_str());
  if (!d) return false;
  while (struct dirent* ent = readdir(d)) {
    if (strcmp(ent->d_name, ".") != 0 && strcmp(ent->d_name, "..") != 0)
      names.push_back(ent->d_name);
  }
  closedir(d);
  return true;
#endif
}

bool mkdir_p_host(const std::string& host) {
  if (host.empty()) return false;
  std::string cur = host;
  for (size_t i = 1; i < cur.size(); ++i) {
    if (is_sep(cur[i])) {
      const char saved = cur[i];
      cur[i] = 0;
      shellhelpers::mk_dir(cur.c_str());  // EEXIST is fine
      cur[i] = saved;
    }
  }
  shellhelpers::mk_dir(cur.c_str());
  bool is_dir = false;
  return host_stat(host, &is_dir) && is_dir;
}

bool copy_file_host(const std::string& src, const std::string& dst) {
  FILE* in = fopen(src.c_str(), "rb");
  if (!in) return false;
  FILE* out = fopen(dst.c_str(), "wb");
  if (!out) { fclose(in); return false; }
  char buf[65536];
  bool ok = true;
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
    if (fwrite(buf, 1, n, out) != n) { ok = false; break; }
  }
  if (ferror(in)) ok = false;
  fclose(in);
  if (fclose(out) != 0) ok = false;
  if (!ok) remove(dst.c_str());  // never leave a partial copy looking whole
  return ok;
}

int remove_host(const std::string& host, bool is_dir) {
  if (is_dir) {
#ifdef _WIN32
    return _rmdir(host.c_str());
#else
    return rmdir(host.c_str());
#endif
  }
  return remove(host.c_str());
}

// Recursive delete of a host path already inside the VFS. Returns
// false (and records) if anything survives.
bool delete_tree(ctx& c, const std::string& guest, const std::string& host,
                 bool is_dir) {
  if (!is_dir) {
    if (remove_host(host, false) != 0) {
      c.fail(ERR_ACCESS_DENIED_, "delete failed on", guest);
      return false;
    }
    return true;
  }
  std::vector<std::string> names;
  if (!host_list_dir(host, names)) {
    c.fail(ERR_ACCESS_DENIED_, "cannot enumerate directory", guest);
    return false;
  }
  bool ok = true;
  for (const std::string& name : names) {
    const std::string child_host = host + "/" + name;
    const std::string child_guest = join_guest(guest, name);
    bool child_is_dir = false;
    if (!host_stat(child_host, &child_is_dir)) continue;  // vanished
    if (child_is_dir && (c.flags & FOF_NORECURSION_)) {
      ok = false;  // subdirectories are left, by request
      continue;
    }
    if (!delete_tree(c, child_guest, child_host, child_is_dir)) ok = false;
  }
  if (remove_host(host, true) != 0) {
    if (c.flags & FOF_NORECURSION_) {
      char line[320];
      snprintf(line, sizeof(line),
               "shell: SHFileOperation delete '%s' -> directory left "
               "(FOF_NORECURSION, subdirectories remain)",
               guest.c_str());
      log_line(line);
      c.aborted = true;
      if (!c.first_error) c.first_error = DE_OPCANCELLED_;
    } else {
      c.fail(ERR_ACCESS_DENIED_, "delete directory failed on", guest);
    }
    return false;
  }
  return ok;
}

// Recursive copy; dst dir is created/merged. FOF_NORECURSION creates
// the destination directory but does not descend into it.
bool copy_tree(ctx& c, const std::string& src_guest, const std::string& src,
               const std::string& dst_guest, const std::string& dst,
               bool src_is_dir) {
  if (!src_is_dir) {
    if (!copy_file_host(src, dst)) {
      c.fail(ERR_ACCESS_DENIED_, "copy failed on", src_guest);
      return false;
    }
    return true;
  }
  if (!mkdir_p_host(dst)) {
    c.fail(ERR_PATH_NOT_FOUND_, "cannot create destination directory",
           dst_guest);
    return false;
  }
  if (c.flags & FOF_NORECURSION_) {
    char line[320];
    snprintf(line, sizeof(line),
             "shell: SHFileOperation copy '%s' -> directory created, "
             "contents skipped (FOF_NORECURSION)",
             src_guest.c_str());
    log_line(line);
    return true;
  }
  std::vector<std::string> names;
  if (!host_list_dir(src, names)) {
    c.fail(ERR_ACCESS_DENIED_, "cannot enumerate directory", src_guest);
    return false;
  }
  bool ok = true;
  for (const std::string& name : names) {
    const std::string child_src = src + "/" + name;
    bool child_is_dir = false;
    if (!host_stat(child_src, &child_is_dir)) continue;
    if (!copy_tree(c, join_guest(src_guest, name), child_src,
                   join_guest(dst_guest, name), dst + "/" + name,
                   child_is_dir))
      ok = false;
  }
  return ok;
}

// Move one item whose destination does not yet exist (or is a
// directory to merge into): host rename first, copy+delete across
// VFS roots / filesystems.
bool move_item(ctx& c, const std::string& src_guest, const std::string& src,
               const std::string& dst_guest, const std::string& dst,
               bool src_is_dir, bool dst_exists) {
  if (!dst_exists && rename(src.c_str(), dst.c_str()) == 0) return true;
  if (!copy_tree(c, src_guest, src, dst_guest, dst, src_is_dir))
    return false;
  // Copy landed; remove the source. For a merged directory this is
  // the recursive delete of the original tree.
  ctx del_ctx;
  del_ctx.flags = c.flags & (u16)~FOF_NORECURSION_;
  if (!delete_tree(del_ctx, src_guest, src, src_is_dir)) {
    c.aborted = true;
    if (!c.first_error)
      c.first_error = del_ctx.first_error ? del_ctx.first_error
                                          : DE_UNKNOWN_ERROR_;
    char line[320];
    snprintf(line, sizeof(line),
             "shell: SHFileOperation move '%s' -> copied but source "
             "could not be removed",
             src_guest.c_str());
    log_line(line);
    return false;
  }
  return true;
}

// Expand one pFrom entry: wildcard entries become every matching
// child of the source directory; plain entries pass through (their
// existence is checked per item so partial failures still process
// the rest). Returns false if a wildcard matched nothing.
bool expand_source(ctx& c, const std::string& guest,
                   std::vector<std::string>& out) {
  if (!has_wildcard(guest)) {
    out.push_back(guest);
    return true;
  }
  const std::string parent = guest_parent(guest);
  const std::string pattern = guest_basename(guest);
  std::string parent_host;
  if (!resolve_guest(parent.empty() ? "." : parent, parent_host)) {
    c.fail(ERR_PATH_NOT_FOUND_, "wildcard source directory unresolvable",
           guest);
    return false;
  }
  std::vector<std::string> names;
  if (!host_list_dir(parent_host, names)) {
    c.fail(ERR_PATH_NOT_FOUND_, "wildcard source directory missing", guest);
    return false;
  }
  size_t matched = 0;
  for (const std::string& name : names) {
    if (!wildcard_match(pattern.c_str(), name.c_str())) continue;
    if (c.flags & FOF_FILESONLY_) {
      bool is_dir = false;
      if (host_stat(parent_host + "/" + name, &is_dir) && is_dir) continue;
    }
    out.push_back(parent.empty() ? name : join_guest(parent, name));
    ++matched;
  }
  if (matched == 0) {
    c.fail(ERR_FILE_NOT_FOUND_, "wildcard matched no files", guest);
    return false;
  }
  return true;
}

// "Copy of <name>", "Copy (2) of <name>", ... in the same directory,
// first name that does not exist in the VFS.
std::string collision_name(const std::string& guest_dest) {
  const std::string parent = guest_parent(guest_dest);
  const std::string base = guest_basename(guest_dest);
  for (int n = 1; n < 1000; ++n) {
    char candidate[512];
    if (n == 1)
      snprintf(candidate, sizeof(candidate), "Copy of %s", base.c_str());
    else
      snprintf(candidate, sizeof(candidate), "Copy (%d) of %s", n,
               base.c_str());
    const std::string guest =
        parent.empty() ? std::string(candidate)
                       : join_guest(parent, candidate);
    std::string host;
    bool is_dir = false;
    if (!resolve_guest(guest, host) || !host_stat(host, &is_dir))
      return guest;
  }
  return guest_dest;
}

bool host_path_inside(const std::string& parent, const std::string& child) {
  // Host paths from the VFS use '/' joins; compare case-insensitively
  // (guest semantics) on a component boundary.
  if (child.size() <= parent.size()) return false;
  for (size_t i = 0; i < parent.size(); ++i)
    if (lower_ascii(parent[i]) != lower_ascii(child[i])) return false;
  return is_sep(child[parent.size()]);
}

bool host_paths_equal(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i)
    if (lower_ascii(a[i]) != lower_ascii(b[i])) return false;
  return true;
}

// True when the resolved host path IS a drive root, however the
// guest spelled it ("C:\\", "C:\\users\\..", relative ".." at root).
bool resolves_to_drive_root(const std::string& guest,
                            const std::string& host) {
  std::string h = host;
  while (h.size() > 1 && is_sep(h.back())) h.pop_back();
  std::vector<std::string> roots = {"C:\\"};
  if (guest.size() >= 2 && guest[1] == ':')
    roots.push_back(guest.substr(0, 2) + "\\");
  for (const std::string& root : roots) {
    std::string root_host;
    if (!resolve_guest(root, root_host)) continue;
    while (root_host.size() > 1 && is_sep(root_host.back()))
      root_host.pop_back();
    if (host_paths_equal(root_host, h)) return true;
  }
  return false;
}

// One copy/move/rename item to a fully determined guest destination.
bool transfer_item(ctx& c, u32 wfunc, const std::string& src_guest,
                   const std::string& dst_guest_in) {
  if (is_drive_root(src_guest)) {
    c.fail(DE_ROOTDIR_, "refusing to copy/move a drive root", src_guest);
    return false;
  }
  std::string src_host, dst_host;
  if (!resolve_guest(src_guest, src_host)) {
    c.fail(ERR_PATH_NOT_FOUND_, "source outside VFS / unresolvable",
           src_guest);
    return false;
  }
  bool src_is_dir = false;
  if (!host_stat(src_host, &src_is_dir)) {
    c.fail(ERR_FILE_NOT_FOUND_, "source does not exist", src_guest);
    return false;
  }
  if (resolves_to_drive_root(src_guest, src_host)) {
    c.fail(DE_ROOTDIR_, "refusing to copy/move a drive root", src_guest);
    return false;
  }
  std::string dst_guest = dst_guest_in;
  if (!resolve_guest(dst_guest, dst_host)) {
    c.fail(ERR_PATH_NOT_FOUND_, "destination outside VFS / unresolvable",
           dst_guest);
    return false;
  }
  bool dst_is_dir = false;
  bool dst_exists = host_stat(dst_host, &dst_is_dir);
  if (host_paths_equal(src_host, dst_host)) {
    if (c.flags & FOF_RENAMEONCOLLISION_) {
      // Copying a file onto itself with collision renaming is the
      // classic "make a copy here" pattern.
      dst_guest = collision_name(dst_guest);
      if (!resolve_guest(dst_guest, dst_host)) {
        c.fail(ERR_PATH_NOT_FOUND_, "collision destination unresolvable",
               dst_guest);
        return false;
      }
      c.mappings.push_back({dst_guest_in, dst_guest});
      dst_exists = false;
      dst_is_dir = false;
    } else {
      c.fail(DE_SAMEFILE_, "source and destination are the same file",
             src_guest);
      return false;
    }
  }
  if (src_is_dir && host_path_inside(src_host, dst_host)) {
    c.fail(DE_DESTSUBTREE_, "destination is inside the source directory",
           dst_guest);
    return false;
  }
  if (dst_exists && src_is_dir && !dst_is_dir) {
    c.fail(DE_FLDDESTISFILE_, "cannot copy a directory onto a file",
           dst_guest);
    return false;
  }
  if (dst_exists && !src_is_dir && dst_is_dir) {
    c.fail(DE_FILEDESTISFLD_, "cannot copy a file onto a directory",
           dst_guest);
    return false;
  }
  if (dst_exists && (c.flags & FOF_RENAMEONCOLLISION_) &&
      !(src_is_dir && dst_is_dir)) {
    const std::string renamed = collision_name(dst_guest);
    c.mappings.push_back({dst_guest, renamed});
    dst_guest = renamed;
    if (!resolve_guest(dst_guest, dst_host)) {
      c.fail(ERR_PATH_NOT_FOUND_, "collision destination unresolvable",
             dst_guest);
      return false;
    }
    dst_exists = false;
    dst_is_dir = false;
  }
  // Destination parent must exist; create it (logged) rather than
  // failing a save-copy because a folder is missing.
  const std::string dst_parent_guest = guest_parent(dst_guest);
  if (!dst_parent_guest.empty()) {
    std::string parent_host;
    bool parent_is_dir = false;
    if (resolve_guest(dst_parent_guest, parent_host) &&
        !host_stat(parent_host, &parent_is_dir)) {
      if (!mkdir_p_host(parent_host)) {
        c.fail(ERR_PATH_NOT_FOUND_, "cannot create destination directory",
               dst_parent_guest);
        return false;
      }
      char line[320];
      snprintf(line, sizeof(line),
               "shell: SHFileOperation created destination directory '%s' "
               "(no confirmation UI on console)",
               dst_parent_guest.c_str());
      log_line(line);
    }
  }
  if (dst_exists && !src_is_dir && !(c.flags & FOF_NOCONFIRMATION_)) {
    char line[320];
    snprintf(line, sizeof(line),
             "shell: SHFileOperation overwriting '%s' without "
             "FOF_NOCONFIRMATION (no confirmation UI on console)",
             dst_guest.c_str());
    log_line(line);
  }
  bool ok;
  if (wfunc == FO_COPY_) {
    ok = copy_tree(c, src_guest, src_host, dst_guest, dst_host, src_is_dir);
  } else {  // FO_MOVE_ / FO_RENAME_
    if (dst_exists && !src_is_dir) remove_host(dst_host, false);
    ok = move_item(c, src_guest, src_host, dst_guest, dst_host, src_is_dir,
                   dst_exists && src_is_dir);
  }
  if (ok) ++c.done;
  return ok;
}

struct mapping_hdr {
  u32 magic;  // 'TRTM'
  u32 count;
  u32 wide;
  u32 reserved;
};
constexpr u32 k_mapping_magic = 0x4D545254u;  // "TRTM"
struct mapping_entry {
  void* psz_old;
  void* psz_new;
  i32 cch_old;
  i32 cch_new;
};

// hNameMappings points at a NULL-terminated SHNAMEMAPPING[A/W] array;
// our header sits 16 bytes before it so SHFreeNameMappings can free
// the whole block (entries + strings) in one free().
void* build_mappings(const ctx& c, bool wide) {
  const size_t count = c.mappings.size();
  size_t string_bytes = 0;
  for (const auto& m : c.mappings) {
    if (wide) {
      string_bytes += (utf8_to_utf16_str(m.first).size() +
                       utf8_to_utf16_str(m.second).size()) * sizeof(u16);
    } else {
      string_bytes += m.first.size() + 1 + m.second.size() + 1;
    }
  }
  const size_t total = sizeof(mapping_hdr) +
                       (count + 1) * sizeof(mapping_entry) + string_bytes;
  u8* block = (u8*)malloc(total);
  if (!block) return nullptr;
  mapping_hdr hdr{k_mapping_magic, (u32)count, wide ? 1u : 0u, 0};
  memcpy(block, &hdr, sizeof(hdr));
  mapping_entry* entries =
      (mapping_entry*)(block + sizeof(mapping_hdr));
  u8* strings = block + sizeof(mapping_hdr) +
                (count + 1) * sizeof(mapping_entry);
  for (size_t i = 0; i < count; ++i) {
    const std::string& old_g = c.mappings[i].first;
    const std::string& new_g = c.mappings[i].second;
    if (wide) {
      const std::vector<u16> ow = utf8_to_utf16_str(old_g);
      const std::vector<u16> nw = utf8_to_utf16_str(new_g);
      entries[i].psz_old = strings;
      memcpy(strings, ow.data(), ow.size() * sizeof(u16));
      strings += ow.size() * sizeof(u16);
      entries[i].psz_new = strings;
      memcpy(strings, nw.data(), nw.size() * sizeof(u16));
      strings += nw.size() * sizeof(u16);
      entries[i].cch_old = (i32)ow.size() - 1;
      entries[i].cch_new = (i32)nw.size() - 1;
    } else {
      entries[i].psz_old = strings;
      memcpy(strings, old_g.c_str(), old_g.size() + 1);
      strings += old_g.size() + 1;
      entries[i].psz_new = strings;
      memcpy(strings, new_g.c_str(), new_g.size() + 1);
      strings += new_g.size() + 1;
      entries[i].cch_old = (i32)old_g.size();
      entries[i].cch_new = (i32)new_g.size();
    }
  }
  entries[count] = {nullptr, nullptr, 0, 0};
  return entries;
}

void free_mappings(void* h) {
  if (!h) return;
  u8* block = (u8*)h - sizeof(mapping_hdr);
  mapping_hdr hdr;
  memcpy(&hdr, block, sizeof(hdr));
  if (hdr.magic != k_mapping_magic) {
    log_line("shell: SHFreeNameMappings -> foreign handle, not freeing");
    return;
  }
  free(block);
}

int run(ctx& c, u32 wfunc, const std::vector<std::string>& from,
        const std::vector<std::string>& to) {
  if (wfunc != FO_MOVE_ && wfunc != FO_COPY_ && wfunc != FO_DELETE_ &&
      wfunc != FO_RENAME_) {
    c.fail(DE_INVALIDFILES_, "unknown wFunc", std::to_string(wfunc));
    return c.first_error;
  }
  if (from.empty()) {
    c.fail(DE_INVALIDFILES_, "empty pFrom list", "");
    return c.first_error;
  }

  if (wfunc == FO_DELETE_) {
    if ((c.flags & FOF_ALLOWUNDO_) &&
        !(c.flags & FOF_NOCONFIRMATION_)) {
      // No recycle bin exists. Without NOCONFIRMATION the caller is
      // relying on the undo/confirmation contract; refuse named
      // instead of silently making the delete permanent.
      c.fail(DE_OPCANCELLED_,
             "FOF_ALLOWUNDO without FOF_NOCONFIRMATION: no recycle bin "
             "on console, delete refused",
             from[0]);
      return c.first_error;
    }
    if (c.flags & FOF_ALLOWUNDO_) {
      log_line("shell: SHFileOperation FO_DELETE FOF_ALLOWUNDO -> "
               "permanent delete (no recycle bin on console; "
               "FOF_NOCONFIRMATION set)");
    }
    std::vector<std::string> sources;
    for (const std::string& f : from) expand_source(c, f, sources);
    for (const std::string& src_guest : sources) {
      if (is_drive_root(src_guest)) {
        c.fail(DE_ROOTDIR_, "refusing to delete a drive root", src_guest);
        continue;
      }
      std::string host;
      if (!resolve_guest(src_guest, host)) {
        c.fail(ERR_PATH_NOT_FOUND_, "delete target outside VFS / "
               "unresolvable", src_guest);
        continue;
      }
      bool is_dir = false;
      if (!host_stat(host, &is_dir)) {
        c.fail(ERR_FILE_NOT_FOUND_, "delete target does not exist",
               src_guest);
        continue;
      }
      if (resolves_to_drive_root(src_guest, host)) {
        c.fail(DE_ROOTDIR_, "refusing to delete a drive root", src_guest);
        continue;
      }
      if (!(c.flags & FOF_NOCONFIRMATION_)) {
        char line[320];
        snprintf(line, sizeof(line),
                 "shell: SHFileOperation deleting '%s' without "
                 "FOF_NOCONFIRMATION (no confirmation UI on console)",
                 src_guest.c_str());
        log_line(line);
      }
      if (delete_tree(c, src_guest, host, is_dir)) ++c.done;
    }
    return c.first_error;
  }

  if (wfunc == FO_RENAME_) {
    if (from.size() != 1 || to.size() != 1 || has_wildcard(from[0])) {
      c.fail(DE_INVALIDFILES_,
             "FO_RENAME needs exactly one source and one new name",
             from[0]);
      return c.first_error;
    }
    std::string dst = to[0];
    if (dst.find_first_of("\\/") == std::string::npos &&
        !(dst.size() >= 2 && dst[1] == ':')) {
      const std::string parent = guest_parent(from[0]);
      if (!parent.empty()) dst = join_guest(parent, dst);
    }
    // Rename onto an existing name without collision renaming is an
    // error, not an overwrite (unlike FO_MOVE).
    std::string dst_host;
    bool dst_is_dir = false;
    if (resolve_guest(dst, dst_host) && host_stat(dst_host, &dst_is_dir) &&
        !(c.flags & FOF_RENAMEONCOLLISION_)) {
      std::string src_host;
      if (!resolve_guest(from[0], src_host) ||
          !host_paths_equal(src_host, dst_host)) {
        c.fail(ERR_ALREADY_EXISTS_, "rename destination already exists",
               dst);
        return c.first_error;
      }
    }
    transfer_item(c, wfunc, from[0], dst);
    return c.first_error;
  }

  // FO_COPY / FO_MOVE
  if (to.empty()) {
    c.fail(DE_INVALIDFILES_, "empty pTo list", from[0]);
    return c.first_error;
  }
  if (c.flags & FOF_MULTIDESTFILES_) {
    bool any_wildcard = false;
    for (const std::string& f : from) any_wildcard |= has_wildcard(f);
    if (any_wildcard || from.size() != to.size()) {
      c.fail(DE_MANYDEST_,
             "FOF_MULTIDESTFILES needs one destination per source and "
             "no wildcards",
             from[0]);
      return c.first_error;
    }
    for (size_t i = 0; i < from.size(); ++i)
      transfer_item(c, wfunc, from[i], to[i]);
    return c.first_error;
  }
  if (to.size() != 1) {
    c.fail(DE_MANYDEST_,
           "multiple pTo entries without FOF_MULTIDESTFILES", to[0]);
    return c.first_error;
  }
  std::vector<std::string> sources;
  for (const std::string& f : from) expand_source(c, f, sources);
  if (sources.empty()) return c.first_error ? c.first_error
                                            : DE_INVALIDFILES_;
  const std::string& dest = to[0];
  std::string dest_host;
  bool dest_is_dir = false;
  const bool dest_exists =
      resolve_guest(dest, dest_host) && host_stat(dest_host, &dest_is_dir);
  const bool dest_trailing_sep = !dest.empty() && is_sep(dest.back());
  // Destination is a directory when it exists as one, ends in a
  // separator, or several sources target it. A single source to a
  // nonexistent destination takes that destination as its new name
  // (file copy-as / directory rename semantics).
  const bool dest_is_directory =
      (dest_exists && dest_is_dir) || dest_trailing_sep ||
      sources.size() > 1;
  if (sources.size() > 1 && dest_exists && !dest_is_dir) {
    c.fail(DE_MANYSRC1DEST_,
           "multiple sources but destination is a file", dest);
    return c.first_error;
  }
  for (const std::string& src_guest : sources) {
    const std::string dst_guest =
        dest_is_directory
            ? join_guest(strip_trailing_seps(dest),
                         guest_basename(src_guest))
            : dest;
    transfer_item(c, wfunc, src_guest, dst_guest);
  }
  return c.first_error;
}

// Parse a double-NUL-terminated multi-string. Caps guard against a
// caller handing us a single-NUL string (we would otherwise walk off
// into whatever follows it in guest memory).
bool parse_list_w(const u16* p, std::vector<std::string>& out) {
  size_t scanned = 0;
  while (p[0] != 0) {
    size_t len = 0;
    while (p[len] != 0) {
      ++len;
      if (++scanned > 65536 || len > 4096) return false;
    }
    char buf[4096];
    if (trt_utf16_to_utf8(p, buf, sizeof(buf)) != 0) return false;
    out.push_back(buf);
    if (out.size() > 1024) return false;
    p += len + 1;
    ++scanned;
  }
  return true;
}

bool parse_list_a(const char* p, std::vector<std::string>& out) {
  size_t scanned = 0;
  while (p[0] != 0) {
    size_t len = 0;
    while (p[len] != 0) {
      ++len;
      if (++scanned > 65536 || len > 4096) return false;
    }
    // ANSI bytes are Latin-1 here; re-encode as utf8 for the core.
    std::string s;
    for (size_t i = 0; i < len; ++i) {
      const u8 ch = (u8)p[i];
      if (ch < 0x80) {
        s.push_back((char)ch);
      } else {
        s.push_back((char)(0xC0 | (ch >> 6)));
        s.push_back((char)(0x80 | (ch & 0x3F)));
      }
    }
    out.push_back(s);
    if (out.size() > 1024) return false;
    p += len + 1;
    ++scanned;
  }
  return true;
}

// SHFILEOPSTRUCT[A/W] PE64 layout: hwnd@0, wFunc@8, pFrom@16, pTo@24,
// fFlags(u16)@32, fAnyOperationsAborted(i32)@36, hNameMappings@40,
// lpszProgressTitle@48.
int entry(void* op, bool wide) {
  if (!op) {
    log_line("shell: SHFileOperation NULL op -> ERROR_INVALID_PARAMETER");
    return ERR_INVALID_PARAMETER_;
  }
  u8* s = (u8*)op;
  u32 wfunc = 0;
  u16 flags = 0;
  void* p_from = nullptr;
  void* p_to = nullptr;
  void* title = nullptr;
  memcpy(&wfunc, s + 8, 4);
  memcpy(&p_from, s + 16, 8);
  memcpy(&p_to, s + 24, 8);
  memcpy(&flags, s + 32, 2);
  memcpy(&title, s + 48, 8);
  ctx c;
  c.flags = flags;
  std::vector<std::string> from, to;
  bool parsed = p_from != nullptr &&
                (wide ? parse_list_w((const u16*)p_from, from)
                      : parse_list_a((const char*)p_from, from));
  if (parsed && p_to)
    parsed = wide ? parse_list_w((const u16*)p_to, to)
                  : parse_list_a((const char*)p_to, to);
  int rc;
  if (!parsed) {
    c.fail(DE_INVALIDFILES_, "pFrom/pTo missing or not a double-NUL list",
           "");
    rc = c.first_error;
  } else {
    rc = run(c, wfunc, from, to);
  }
  const i32 aborted = c.aborted ? 1 : 0;
  memcpy(s + 36, &aborted, 4);
  void* mappings = nullptr;
  if (flags & FOF_WANTMAPPINGHANDLE_) mappings = build_mappings(c, wide);
  memcpy(s + 40, &mappings, 8);
  char line[256];
  snprintf(line, sizeof(line),
           "shell: SHFileOperation%s wFunc=%u flags=0x%04x sources=%zu "
           "done=%d aborted=%d -> %d%s",
           wide ? "W" : "A", wfunc, flags, from.size(), c.done, aborted,
           rc, title ? " (progress title ignored: no UI)" : "");
  log_line(line);
  return rc;
}

}  // namespace fileop

int TRT_GUEST_ABI shell_SHFileOperationW(void* op) {
  return fileop::entry(op, true);
}

int TRT_GUEST_ABI shell_SHFileOperationA(void* op) {
  return fileop::entry(op, false);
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
  char p8[1024];
  if (pidl_to_path(pidl, p8, sizeof(p8)) != 0) return 0;
  // proper UTF-8 decode; byte-wise widening mangled non-ASCII names
  const std::vector<u16> wide = fileop::utf8_to_utf16_str(p8);
  const size_t n = wide.size() < k_max_path ? wide.size() : k_max_path;
  memcpy(path, wide.data(), n * sizeof(u16));
  path[k_max_path - 1] = 0;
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

// Real implementation in the IShellItem section below
// (shellitem-pidl lane); forward-declared for the registry.
int TRT_GUEST_ABI shell_SHCreateItemFromParsingName(const u16* path,
                                                   void* pbc,
                                                   const void* riid,
                                                   void** ppv);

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


// run388: PrivateExtractIconsW over the same PE group-icon scan
// ExtractIconExW uses. phicon receives the icons, piconid (when given)
// the resource ids -- the scan has no per-icon ids, so the icon index
// is reported, matching the index the caller asked from.
u32 TRT_GUEST_ABI shell_PrivateExtractIconsW(const u16* file, int index,
                                             int cx_icon, int cy_icon,
                                             void** phicon, u32* piconid,
                                             u32 n_icons, u32 flags) {
  (void)cx_icon; (void)cy_icon; (void)flags;
  if (!file) return 0;
  char nm[512] = "";
  if (trt_utf16_to_utf8(file, nm, sizeof(nm)) != 0) nm[0] = 0;
  if (!phicon) return extract_icons_common(nm, -1, nullptr, nullptr, 0);
  const u32 got = extract_icons_common(nm, index, phicon, nullptr, n_icons);
  if (piconid) {
    for (u32 i = 0; i < got; ++i) piconid[i] = (u32)(index + (int)i);
  }
  return got;
}

// run389: SHGetImageList is shell32 ordinal 727 (the only Wallpaper
// Engine named import still unregistered). There is no system image
// list on the console, so this fails honestly: *ppv is nulled and
// E_NOTIMPL returned, never a fake IImageList.
i32 TRT_GUEST_ABI shell_SHGetImageList(int i_image_list, const void* riid,
                                       void** ppv) {
  (void)i_image_list; (void)riid;
  if (!ppv) return (i32)0x80004003;  // E_POINTER
  *ppv = nullptr;
  return (i32)0x80004001;  // E_NOTIMPL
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
  // Proper UTF-8 decode (the old byte-wise widening mangled non-ASCII
  // names); payload is the UTF-16 guest path, NUL-terminated.
  const std::vector<u16> wide = fileop::utf8_to_utf16_str(utf8_path);
  if (wide.size() > 4000) return nullptr;  // cb is a u16
  const u16 cb = (u16)(2 + 1 + wide.size() * 2);
  const size_t total = (size_t)cb + 2;
  u8* pidl = (u8*)malloc(total);
  if (!pidl) return nullptr;
  memcpy(pidl, &cb, 2);
  pidl[2] = k_pidl_file;
  memcpy(pidl + 3, wide.data(), wide.size() * 2);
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

// Decode a Tiramisu PIDL into a UTF-8 path. Multi-item PIDLs (ILCombine /
// ILAppendID results) join their segments: a CSIDL segment resolves to its
// folder path, a relative file segment appends under the previous segment,
// an absolute file segment resets the base. Returns 0 on success.
int pidl_to_path(const void* pidl, char* out, u32 cap) {
  if (!pidl || !out || cap == 0) return 1;
  out[0] = 0;
  std::string result;
  const u8* p = (const u8*)pidl;
  bool any = false;
  for (u32 guard = 0; guard < 4096; ++guard) {
    u16 cb = 0;
    memcpy(&cb, p, 2);
    if (cb == 0) break;
    if (cb < 3) return 1;
    std::string segment;
    if (p[2] == k_pidl_file) {
      const u32 max_chars = (cb - 3) / 2;
      std::vector<u16> wide;
      for (u32 i = 0; i < max_chars; ++i) {
        u16 ch = 0;  // unaligned: the string starts at odd offset 3
        memcpy(&ch, p + 3 + 2 * i, 2);
        wide.push_back(ch);
        if (!ch) break;
      }
      if (wide.empty() || wide.back() != 0) wide.push_back(0);
      char buf[1024];
      if (trt_utf16_to_utf8(wide.data(), buf, sizeof(buf)) != 0) return 1;
      segment = buf;
    } else if (p[2] == k_pidl_csidl) {
      if (cb < 7) return 1;
      u32 csidl = 0;
      memcpy(&csidl, p + 3, 4);
      char buf[k_max_path];
      if (csidl_path(csidl, buf, sizeof(buf)) != 0) return 1;
      segment = buf;
    } else {
      return 1;
    }
    if (!any || (segment.size() >= 2 && segment[1] == ':')) {
      result = segment;
    } else {
      while (!segment.empty() && (segment[0] == '\\' || segment[0] == '/'))
        segment.erase(0, 1);
      if (!result.empty() && result.back() != '\\' && result.back() != '/')
        result += '\\';
      result += segment;
    }
    any = true;
    p += cb;
  }
  if (!any) return 1;
  if (result.size() + 1 > cap) return 1;
  memcpy(out, result.c_str(), result.size() + 1);
  return 0;
}

// Shared IShellFolder implementation (IShellItem section below); the
// desktop folder delegates to it with the Desktop folder path.
namespace shellitem {
int folder_parse_impl(const std::string& folder, const u16* name,
                      u32* eaten, void** ppidl, u32* attrs);
int make_enum_idlist(const std::string& guest_dir, u32 contf, void** ppv);
int folder_bind_impl(const std::string& folder, const void* pidl,
                     const void* riid, void** ppv);
int folder_compare_impl(const std::string& folder, const void* a,
                        const void* b);
int folder_attrs_impl(const std::string& folder, u32 cidl,
                      const void** apidl, u32* attrs);
int folder_display_impl(const std::string& folder, const void* pidl,
                        u32 flags, void* strret);
int folder_set_name_impl(const std::string& folder, const void* pidl,
                         const u16* name, u32 flags, void** ppidl);
}  // namespace shellitem
constexpr const char* k_desktop_path = "C:\\users\\player\\Desktop";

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
  return shellitem::folder_parse_impl(k_desktop_path, name, eaten, ppidl,
                                      attrs);
}
static int TRT_GUEST_ABI desk_EnumObjects(void*, void*, u32 flags,
                                          void** ppenum) {
  if (!ppenum) return E_INVALIDARG_;
  *ppenum = nullptr;
  // The desktop folder enumerates the Desktop directory for real.
  ensure_dir(k_desktop_path);
  return shellitem::make_enum_idlist(k_desktop_path, flags, ppenum);
}
static int TRT_GUEST_ABI desk_BindToObject(void*, const void* pidl, void*,
                                           const void* riid, void** ppv) {
  return shellitem::folder_bind_impl(k_desktop_path, pidl, riid, ppv);
}
static int TRT_GUEST_ABI desk_CompareIDs(void*, i64, const void* a,
                                         const void* b) {
  return shellitem::folder_compare_impl(k_desktop_path, a, b);
}
static int TRT_GUEST_ABI desk_CreateViewObject(void*, void*, const void*,
                                               void** ppv) {
  if (ppv) *ppv = nullptr;
  return (int)0x80004002u;  // E_NOINTERFACE: no Explorer view on console
}
static int TRT_GUEST_ABI desk_GetAttributesOf(void*, u32 cidl,
                                              const void** apidl,
                                              u32* attrs) {
  return shellitem::folder_attrs_impl(k_desktop_path, cidl, apidl, attrs);
}
static int TRT_GUEST_ABI desk_GetUIObjectOf(void*, void*, u32, const void**,
                                           const void*, u32*, void** ppv) {
  if (ppv) *ppv = nullptr;
  return (int)0x80004002u;
}
static int TRT_GUEST_ABI desk_GetDisplayNameOf(void*, const void* pidl,
                                               u32 flags, void* strret) {
  return shellitem::folder_display_impl(k_desktop_path, pidl, flags, strret);
}
static int TRT_GUEST_ABI desk_SetNameOf(void*, void*, const void* pidl,
                                        const u16* name, u32 flags,
                                        void** ppidl) {
  return shellitem::folder_set_name_impl(k_desktop_path, pidl, name, flags,
                                         ppidl);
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
    u16 w[260] = {};
    const std::vector<u16> wd = fileop::utf8_to_utf16_str(f.display);
    memcpy(w, wd.data(),
           (wd.size() < 260 ? wd.size() : 260) * sizeof(u16));
    memcpy(s + 16, w, 520);
  }
  if (flags & SHGFI_TYPENAME) {
    u16 w[80] = {};
    const std::vector<u16> wt = fileop::utf8_to_utf16_str(f.type);
    memcpy(w, wt.data(), (wt.size() < 80 ? wt.size() : 80) * sizeof(u16));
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

// SHFileOperationA is defined with the W form in the fileop section above.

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
  const u32 base = (u32)csidl & 0xFF;
  switch (base) {
    case 0x0000: case 0x0001: case 0x0003: case 0x0004: case 0x000A:
    case 0x0011: case 0x0012: case 0x0031: {
      // virtual folders (Desktop, Internet, Controls, Printers,
      // BitBucket, Drives, Network, Connections): PIDL only, no path.
      // (R9 slice 1: NETHOOD/FONTS/HISTORY/COMMON_APPDATA were wrongly
      // in this list; they are filesystem folders and resolve below.)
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


// ---- Wine POSIX-to-MSIX shell32 export completion (Lane 6) -----------------

// Standard ITEMIDLIST helpers: each SHITEMID starts with a 2-byte cb length,
// terminated by a 2-byte 0x0000 sentinel.
u32 TRT_GUEST_ABI shell_ILGetSize(const void* pidl) {
  if (!pidl) return 0;
  const u8* p = (const u8*)pidl;
  u32 total = 2;  // terminating null cb
  for (u32 guard = 0; guard < 4096; ++guard) {
    u16 cb = 0;
    memcpy(&cb, p, 2);
    if (cb == 0) break;
    total += cb;
    p += cb;
  }
  return total;
}

void* TRT_GUEST_ABI shell_ILGetNext(const void* pidl) {
  if (!pidl) return nullptr;
  const u8* p = (const u8*)pidl;
  u16 cb = 0;
  memcpy(&cb, p, 2);
  if (cb == 0) return nullptr;
  return (void*)(p + cb);
}

void* TRT_GUEST_ABI shell_ILFindLastID(const void* pidl) {
  if (!pidl) return nullptr;
  const u8* p = (const u8*)pidl;
  const u8* last = p;
  for (u32 guard = 0; guard < 4096; ++guard) {
    u16 cb = 0;
    memcpy(&cb, p, 2);
    if (cb == 0) break;
    last = p;
    p += cb;
  }
  return (void*)last;
}

int TRT_GUEST_ABI shell_ILRemoveLastID(void* pidl) {
  if (!pidl) return 0;
  u8* p = (u8*)pidl;
  u16 first_cb = 0;
  memcpy(&first_cb, p, 2);
  if (first_cb == 0) return 0;
  u8* last = (u8*)shell_ILFindLastID(pidl);
  last[0] = 0;
  last[1] = 0;
  return 1;
}

void* TRT_GUEST_ABI shell_ILClone(const void* pidl) {
  if (!pidl) return nullptr;
  const u32 sz = shell_ILGetSize(pidl);
  void* out = malloc(sz);
  if (!out) return nullptr;
  memcpy(out, pidl, sz);
  return out;
}

void* TRT_GUEST_ABI shell_ILCloneFirst(const void* pidl) {
  if (!pidl) return nullptr;
  u16 cb = 0;
  memcpy(&cb, pidl, 2);
  u8* out = (u8*)malloc((size_t)cb + 2);
  if (!out) return nullptr;
  if (cb) memcpy(out, pidl, cb);
  out[cb] = 0;
  out[cb + 1] = 0;
  return out;
}

void* TRT_GUEST_ABI shell_ILCombine(const void* pidl1, const void* pidl2) {
  if (!pidl1 && !pidl2) return nullptr;
  if (!pidl1) return shell_ILClone(pidl2);
  if (!pidl2) return shell_ILClone(pidl1);
  const u32 sz1 = shell_ILGetSize(pidl1);
  const u32 sz2 = shell_ILGetSize(pidl2);
  const u32 prefix = sz1 >= 2 ? sz1 - 2 : 0;
  u8* out = (u8*)malloc((size_t)prefix + sz2);
  if (!out) return nullptr;
  if (prefix) memcpy(out, pidl1, prefix);
  memcpy(out + prefix, pidl2, sz2);
  return out;
}

int TRT_GUEST_ABI shell_ILIsEqual(const void* pidl1, const void* pidl2) {
  if (pidl1 == pidl2) return 1;
  if (!pidl1 || !pidl2) return 0;
  const u32 sz1 = shell_ILGetSize(pidl1);
  const u32 sz2 = shell_ILGetSize(pidl2);
  if (sz1 != sz2) return 0;
  return memcmp(pidl1, pidl2, sz1) == 0 ? 1 : 0;
}

void* TRT_GUEST_ABI shell_ILFindChild(const void* parent, const void* child) {
  if (!parent || !child) return nullptr;
  const u8* p1 = (const u8*)parent;
  const u8* p2 = (const u8*)child;
  for (u32 guard = 0; guard < 4096; ++guard) {
    u16 cb1 = 0, cb2 = 0;
    memcpy(&cb1, p1, 2);
    memcpy(&cb2, p2, 2);
    if (cb1 == 0) return (void*)p2;
    if (cb1 != cb2 || memcmp(p1, p2, cb1) != 0) return nullptr;
    p1 += cb1;
    p2 += cb2;
  }
  return nullptr;
}

int TRT_GUEST_ABI shell_ILIsParent(const void* parent, const void* child,
                                   int immediate) {
  const u8* rem = (const u8*)shell_ILFindChild(parent, child);
  if (!rem) return 0;
  u16 cb = 0;
  memcpy(&cb, rem, 2);
  if (cb == 0) return 0;  // equal is not parent
  if (!immediate) return 1;
  u16 next_cb = 0;
  memcpy(&next_cb, rem + cb, 2);
  return next_cb == 0 ? 1 : 0;
}

void* TRT_GUEST_ABI shell_ILCreateFromPathW(const u16* path) {
  if (!path || !path[0]) return nullptr;
  char p8[1024];
  if (trt_utf16_to_utf8(path, p8, sizeof(p8)) != 0) return nullptr;
  return pidl_from_path(p8);
}

void* TRT_GUEST_ABI shell_ILCreateFromPathA(const char* path) {
  if (!path || !path[0]) return nullptr;
  return pidl_from_path(path);
}

int TRT_GUEST_ABI shell_SHILCreateFromPath(const u16* path, void** ppidl,
                                           u32* rgfln_out) {
  if (!path || !ppidl) return E_INVALIDARG_;
  *ppidl = shell_ILCreateFromPathW(path);
  if (!*ppidl) return (int)0x8007000Eu;  // E_OUTOFMEMORY
  if (rgfln_out) *rgfln_out = 0;
  return S_OK_;
}

int TRT_GUEST_ABI shell_SHGetKnownFolderIDList(const u8* rfid, u32 flags,
                                               void* token, void** ppidl) {
  (void)token;
  if (!rfid || !ppidl) return E_INVALIDARG_;
  *ppidl = nullptr;
  char p8[k_max_path];
  if (knownfolder_path(rfid, p8, sizeof(p8)) != 0) return E_FAIL_;
  if (should_create_folder(p8, (flags & 0x8000u) != 0,
                           (flags & 0x0400u) != 0))
    ensure_dir(p8);
  *ppidl = pidl_from_path(p8);
  return *ppidl ? S_OK_ : (int)0x8007000Eu;
}

int TRT_GUEST_ABI shell_SHGetFolderPathAndSubDirW(void* hwnd, u32 csidl,
                                                  void* token, u32 flags,
                                                  const u16* subdir,
                                                  u16* path_out) {
  if (!path_out) return E_INVALIDARG_;
  const int hr = shell_SHGetFolderPathW(hwnd, csidl, token, flags, path_out);
  if (hr != S_OK_) return hr;
  if (subdir && subdir[0]) {
    u32 len = 0;
    while (path_out[len] && len < k_max_path - 1) ++len;
    if (len > 0 && path_out[len - 1] != '\\' && path_out[len - 1] != '/' &&
        len + 1 < k_max_path) {
      path_out[len++] = '\\';
    }
    const u16* s = subdir;
    while (*s == '\\' || *s == '/') ++s;
    while (*s && len + 1 < k_max_path) path_out[len++] = *s++;
    path_out[len] = 0;
    if ((csidl | flags) & CSIDL_FLAG_CREATE) {
      char p8[k_max_path];
      u32 i = 0;
      for (; path_out[i] && i + 1 < k_max_path; ++i)
        p8[i] = (char)(path_out[i] & 0x7Fu);
      p8[i] = 0;
      ensure_dir(p8);
    }
  }
  return S_OK_;
}

int TRT_GUEST_ABI shell_SHGetFolderPathAndSubDirA(void* hwnd, u32 csidl,
                                                  void* token, u32 flags,
                                                  const char* subdir,
                                                  char* path_out) {
  if (!path_out) return E_INVALIDARG_;
  u16 wsub[k_max_path];
  u16 wout[k_max_path];
  if (subdir) {
    utf8_to_utf16(subdir, wsub, k_max_path);
  } else {
    wsub[0] = 0;
  }
  const int hr = shell_SHGetFolderPathAndSubDirW(
      hwnd, csidl, token, flags, subdir ? wsub : nullptr, wout);
  if (hr != S_OK_) return hr;
  u32 i = 0;
  for (; wout[i] && i + 1 < k_max_path; ++i) path_out[i] = (char)(wout[i] & 0x7Fu);
  path_out[i] = 0;
  return S_OK_;
}

int TRT_GUEST_ABI shell_SHGetPathFromIDListEx(const void* pidl, u16* path,
                                              u32 cch, u32 opts) {
  (void)opts;
  if (!pidl || !path || cch == 0) return 0;
  path[0] = 0;
  char p8[1024];
  if (pidl_to_path(pidl, p8, sizeof(p8)) != 0) return 0;
  const std::vector<u16> wide = fileop::utf8_to_utf16_str(p8);
  const size_t n = wide.size() < cch ? wide.size() : cch;
  memcpy(path, wide.data(), n * sizeof(u16));
  path[cch - 1] = 0;
  return 1;
}

int TRT_GUEST_ABI shell_SHCreateDirectory(void* hwnd, const u16* path) {
  return shell_SHCreateDirectoryExW(hwnd, path, nullptr);
}

void* TRT_GUEST_ABI shell_SHAlloc(u64 cb) {
  return malloc((size_t)(cb ? cb : 1));
}

void TRT_GUEST_ABI shell_SHFree(void* p) {
  free(p);
}

void TRT_GUEST_ABI shell_SHFreeNameMappings(void* h) {
  // Frees the SHNAMEMAPPING array SHFileOperation built for
  // FOF_WANTMAPPINGHANDLE (entries + strings, one block). A foreign
  // handle is logged and left alone rather than freed blind.
  fileop::free_mappings(h);
}

int TRT_GUEST_ABI shell_IsUserAnAdmin(void) {
  return 0;  // MSIX UWP sandbox runs as standard non-elevated user
}

u32 TRT_GUEST_ABI shell_SHRestricted(u32 rest) {
  (void)rest;
  return 0;  // No Group Policy shell restrictions active in MSIX
}

static bool lookup_msix_env(const char* name, char* out, u32 cap) {
  struct { const char* k; const char* v; } defaults[] = {
      {"USERPROFILE", "C:\\users\\player"},
      {"APPDATA", "C:\\users\\player\\AppData\\Roaming"},
      {"LOCALAPPDATA", "C:\\users\\player\\AppData\\Local"},
      {"PROGRAMDATA", "C:\\ProgramData"},
      {"ALLUSERSPROFILE", "C:\\ProgramData"},
      {"PROGRAMFILES", "C:\\Program Files"},
      {"PROGRAMFILES(X86)", "C:\\Program Files (x86)"},
      {"WINDIR", "C:\\Windows"},
      {"SYSTEMROOT", "C:\\Windows"},
      {"TEMP", "C:\\users\\player\\AppData\\Local\\Temp"},
      {"TMP", "C:\\users\\player\\AppData\\Local\\Temp"},
      {"HOMEDRIVE", "C:"},
      {"HOMEPATH", "\\users\\player"},
      {"SYSTEMDRIVE", "C:"},
  };
  for (u32 i = 0; i < sizeof(defaults) / sizeof(defaults[0]); ++i) {
    const char* a = name;
    const char* b = defaults[i].k;
    bool eq = true;
    while (*a || *b) {
      char ca = *a++, cb = *b++;
      if (ca >= 'a' && ca <= 'z') ca = (char)(ca - 32);
      if (cb >= 'a' && cb <= 'z') cb = (char)(cb - 32);
      if (ca != cb) { eq = false; break; }
    }
    if (eq) {
      snprintf(out, cap, "%s", defaults[i].v);
      return true;
    }
  }
  const char* ev = getenv(name);
  if (ev && ev[0]) {
    snprintf(out, cap, "%s", ev);
    return true;
  }
  return false;
}

u32 TRT_GUEST_ABI shell_DoEnvironmentSubstA(char* psz_src, u32 cch_src) {
  if (!psz_src || cch_src == 0) return 0;
  std::string out;
  out.reserve(cch_src);
  for (const char* p = psz_src; *p;) {
    if (*p == '%') {
      const char* end = strchr(p + 1, '%');
      if (end && end > p + 1 && (size_t)(end - (p + 1)) < 128) {
        char var[128];
        const size_t vlen = (size_t)(end - (p + 1));
        memcpy(var, p + 1, vlen);
        var[vlen] = 0;
        char val[k_max_path];
        if (lookup_msix_env(var, val, sizeof(val))) {
          out.append(val);
          p = end + 1;
          continue;
        }
      }
    }
    out.push_back(*p++);
  }
  if (out.size() + 1 > cch_src) {
    return (u32)(strlen(psz_src) & 0xFFFFu);  // HIWORD=FALSE, LOWORD=orig len
  }
  memcpy(psz_src, out.c_str(), out.size() + 1);
  return 0x00010000u | (u32)(out.size() & 0xFFFFu);  // HIWORD=TRUE
}

u32 TRT_GUEST_ABI shell_DoEnvironmentSubstW(u16* psz_src, u32 cch_src) {
  if (!psz_src || cch_src == 0) return 0;
  char buf[2048];
  u32 i = 0;
  for (; psz_src[i] && i + 1 < sizeof(buf); ++i)
    buf[i] = (char)(psz_src[i] & 0x7Fu);
  buf[i] = 0;
  const u32 cap = cch_src < sizeof(buf) ? cch_src : (u32)sizeof(buf);
  const u32 res = shell_DoEnvironmentSubstA(buf, cap);
  if ((res >> 16) != 0) {
    utf8_to_utf16(buf, psz_src, cch_src);
  }
  return res;
}

void* TRT_GUEST_ABI shell_FindExecutableW(const u16* file, const u16* dir,
                                          u16* result) {
  if (!result) return (void*)(uintptr_t)2;  // SE_ERR_FNF
  result[0] = 0;
  if (!file || !file[0]) return (void*)(uintptr_t)2;
  u16 candidate[k_max_path];
  u32 n = 0;
  if (dir && dir[0] && file[0] != '\\' && file[0] != '/' &&
      !(file[1] == ':')) {
    for (u32 i = 0; dir[i] && n + 1 < k_max_path; ++i) candidate[n++] = dir[i];
    if (n > 0 && candidate[n - 1] != '\\' && candidate[n - 1] != '/' &&
        n + 1 < k_max_path)
      candidate[n++] = '\\';
  }
  for (u32 i = 0; file[i] && n + 1 < k_max_path; ++i) candidate[n++] = file[i];
  candidate[n] = 0;
  char host[1024];
  if (trt_vfs_resolve_utf16(candidate, host, sizeof(host)) != 0)
    return (void*)(uintptr_t)2;
#ifdef _WIN32
  struct _stat st;
  if (_stat(host, &st) != 0) return (void*)(uintptr_t)2;
#else
  struct stat st;
  if (stat(host, &st) != 0) return (void*)(uintptr_t)2;
#endif
  // R9 slice 2: only an executable resolves to itself (or a .lnk to its
  // target); a document has NO association on console -- say so with
  // SE_ERR_NOASSOC instead of pretending the document is runnable.
  {
    const std::string cand8 = se_utf8(candidate);
    const std::string ext = se_extension(cand8);
    if (ext == ".lnk") {
      trt_shelllink link;
      const std::u16string target =
          trt_shelllink_load(candidate, &link)
              ? trt_shelllink_launch_target(
                    link, std::u16string((const char16_t*)candidate))
              : std::u16string();
      if (!target.empty() &&
          se_extension(se_utf8((const u16*)target.c_str())) == ".exe" &&
          target.size() < k_max_path) {
        for (size_t i = 0; i <= target.size(); ++i)
          result[i] = (u16)target[i];
        return (void*)(uintptr_t)33;
      }
      log_line("shell: FindExecutableW .lnk -> 31 (SE_ERR_NOASSOC: no "
               "executable target)");
      return (void*)(uintptr_t)31;
    }
    if (ext != ".exe" && ext != ".com") {
      char line[256];
      snprintf(line, sizeof(line),
               "shell: FindExecutableW '%.160s' -> 31 (SE_ERR_NOASSOC: "
               "no association on console)",
               cand8.c_str());
      log_line(line);
      return (void*)(uintptr_t)31;
    }
  }
  for (u32 i = 0; i <= n; ++i) result[i] = candidate[i];
  return (void*)(uintptr_t)33;  // > 32 indicates success
}

void* TRT_GUEST_ABI shell_FindExecutableA(const char* file, const char* dir,
                                          char* result) {
  if (!result) return (void*)(uintptr_t)2;
  result[0] = 0;
  if (!file || !file[0]) return (void*)(uintptr_t)2;
  u16 wf[k_max_path], wd[k_max_path], wr[k_max_path];
  utf8_to_utf16(file, wf, k_max_path);
  if (dir) utf8_to_utf16(dir, wd, k_max_path);
  void* r = shell_FindExecutableW(wf, dir ? wd : nullptr, wr);
  if ((uintptr_t)r > 32) {
    u32 i = 0;
    for (; wr[i] && i + 1 < k_max_path; ++i) result[i] = (char)(wr[i] & 0x7Fu);
    result[i] = 0;
  }
  return r;
}

struct sh_query_rb_info {
  u32 cbSize;
  i64 i64Size;
  i64 i64NumItems;
};

int TRT_GUEST_ABI shell_SHQueryRecycleBinW(const u16* root,
                                           sh_query_rb_info* info) {
  (void)root;
  if (!info || info->cbSize < sizeof(sh_query_rb_info)) return E_INVALIDARG_;
  info->i64Size = 0;
  info->i64NumItems = 0;
  return S_OK_;
}

int TRT_GUEST_ABI shell_SHQueryRecycleBinA(const char* root,
                                           sh_query_rb_info* info) {
  (void)root;
  if (!info || info->cbSize < sizeof(sh_query_rb_info)) return E_INVALIDARG_;
  info->i64Size = 0;
  info->i64NumItems = 0;
  return S_OK_;
}

int TRT_GUEST_ABI shell_SHGetSpecialFolderLocation(void* hwnd, int csidl,
                                                   void** ppidl) {
  return shell_SHGetFolderLocation(hwnd, csidl, nullptr, 0, ppidl);
}


// ---- IShellItem / PIDL depth (shellitem-pidl lane) ------------------------
// Real path-backed shell items over the VFS guest namespace (C:\... maps
// through trt_vfs_resolve_utf16 exactly like SHGetFolderPath/SHFileOperation)
// plus the virtual CSIDL folders SHGetFolderLocation already mints PIDLs
// for (Desktop/This PC/Network/...). Existence is enforced at the
// SHCreateItemFromParsingName / SHParseDisplayName layer (real Windows
// fails those for a missing file with ERROR_FILE_NOT_FOUND); PIDL-based
// creation (SHCreateItemFromIDList/SHCreateShellItem) is lexical, matching
// Windows, because the PIDL was already validated when it was minted.
// Parked with named failures, never fake success:
//   - unknown "::{CLSID}" namespace extensions -> E_NOTIMPL (no CLSID
//     shell namespace on console; the classic virtual folders above are
//     mapped both ways)
//   - UNC parsing names -> E_NOTIMPL (no network shares exist)
//   - relative parsing names -> E_INVALIDARG (the shell bridge models no
//     guest current directory to resolve against)
//   - IShellItem2 / IPropertyStore / BHID_DataObject etc -> E_NOINTERFACE
//   - BindToHandler(BHID_EnumItems) on non-desktop virtual folders ->
//     E_NOTIMPL (nothing to enumerate)
namespace shellitem {

constexpr int E_NOTIMPL_ = (int)0x80004001;
constexpr int E_NOINTERFACE_ = (int)0x80004002;
constexpr int S_FALSE_ = 1;
constexpr int HR_FILE_NOT_FOUND = (int)0x80070002;  // HRESULT_FROM_WIN32(2)
constexpr int HR_PATH_NOT_FOUND = (int)0x80070003;  // HRESULT_FROM_WIN32(3)
constexpr int HR_ALREADY_EXISTS = (int)0x800700B7;  // HRESULT_FROM_WIN32(183)
constexpr int HR_OOM = (int)0x8007000E;

// SFGAO_* (shobjidl.h)
constexpr u32 SFGAO_CANCOPY = 0x00000001;
constexpr u32 SFGAO_CANMOVE = 0x00000002;
constexpr u32 SFGAO_CANLINK = 0x00000004;
constexpr u32 SFGAO_STORAGE = 0x00000008;
constexpr u32 SFGAO_CANRENAME = 0x00000010;
constexpr u32 SFGAO_CANDELETE = 0x00000020;
constexpr u32 SFGAO_DROPTARGET = 0x00000100;
constexpr u32 SFGAO_READONLY = 0x00040000;
constexpr u32 SFGAO_STREAM = 0x00400000;
constexpr u32 SFGAO_STORAGEANCESTOR = 0x00800000;
constexpr u32 SFGAO_BROWSABLE = 0x08000000;
constexpr u32 SFGAO_FILESYSANCESTOR = 0x10000000;
constexpr u32 SFGAO_FOLDER = 0x20000000;
constexpr u32 SFGAO_FILESYSTEM = 0x40000000;

// SIGDN_* (shobjidl.h)
constexpr u32 SIGDN_NORMALDISPLAY = 0x00000000;
constexpr u32 SIGDN_PARENTRELATIVEPARSING = 0x80018001;
constexpr u32 SIGDN_DESKTOPABSOLUTEPARSING = 0x80028000;
constexpr u32 SIGDN_PARENTRELATIVEEDITING = 0x80031001;
constexpr u32 SIGDN_DESKTOPABSOLUTEEDITING = 0x8004C000;
constexpr u32 SIGDN_FILESYSPATH = 0x80058000;
constexpr u32 SIGDN_URL = 0x80068000;
constexpr u32 SIGDN_PARENTRELATIVEFORADDRESSBAR = 0x8007C001;
constexpr u32 SIGDN_PARENTRELATIVE = 0x80080001;

// SHGDN_* (shobjidl.h)
constexpr u32 SHGDN_INFOLDER = 0x0001;
constexpr u32 SHGDN_FORPARSING = 0x8000;

// SHCONTF_* (shobjidl.h)
constexpr u32 SHCONTF_FOLDERS = 0x0020;
constexpr u32 SHCONTF_NONFOLDERS = 0x0040;
constexpr u32 SHCONTF_INCLUDEHIDDEN = 0x0080;

bool guid_eq(const void* a, const u8 b[16]) {
  return a && memcmp(a, b, 16) == 0;
}
// IID_IUnknown {00000000-0000-0000-C000-000000000046} is NOT all-zero; the
// desktop folder above historically also accepted all-zero. Accept both
// spellings everywhere so a guest passing either form works.
bool is_iunknown(const void* riid) {
  static const u8 iid[16] = {0, 0, 0, 0, 0, 0, 0, 0,
                             0xC0, 0, 0, 0, 0, 0, 0, 0x46};
  static const u8 zero[16] = {0};
  return guid_eq(riid, iid) || guid_eq(riid, zero);
}
// IID_IShellItem {43826D1E-E718-42EE-BC55-A1E261C37BFE}
bool is_ishell_item(const void* riid) {
  static const u8 iid[16] = {0x1E, 0x6D, 0x82, 0x43, 0x18, 0xE7, 0xEE, 0x42,
                             0xBC, 0x55, 0xA1, 0xE2, 0x61, 0xC3, 0x7B, 0xFE};
  return guid_eq(riid, iid);
}
// IID_IShellFolder {000214E6-0000-0000-C000-000000000046}
bool is_ishell_folder(const void* riid) {
  static const u8 iid[16] = {0xE6, 0x14, 0x02, 0x00, 0, 0, 0, 0,
                             0xC0, 0, 0, 0, 0, 0, 0, 0x46};
  return guid_eq(riid, iid);
}
// IID_IEnumShellItems {70629033-E363-4A28-A567-0DB78006E6D7}
bool is_ienum_shell_items(const void* riid) {
  static const u8 iid[16] = {0x33, 0x90, 0x62, 0x70, 0x63, 0xE3, 0x28, 0x4A,
                             0xA5, 0x67, 0x0D, 0xB7, 0x80, 0x06, 0xE6, 0xD7};
  return guid_eq(riid, iid);
}
// IID_IEnumIDList {000214F2-0000-0000-C000-000000000046}
bool is_ienum_idlist(const void* riid) {
  static const u8 iid[16] = {0xF2, 0x14, 0x02, 0x00, 0, 0, 0, 0,
                             0xC0, 0, 0, 0, 0, 0, 0, 0x46};
  return guid_eq(riid, iid);
}
// BHID_SFObject {3981E225-F559-11D3-8E3A-00C04F6837D5}
bool is_bhid_sfobject(const void* bhid) {
  static const u8 iid[16] = {0x25, 0xE2, 0x81, 0x39, 0x59, 0xF5, 0xD3, 0x11,
                             0x8E, 0x3A, 0x00, 0xC0, 0x4F, 0x68, 0x37, 0xD5};
  return guid_eq(bhid, iid);
}
// BHID_EnumItems {94F60519-2850-4924-AA5A-D15E84868039}
bool is_bhid_enum_items(const void* bhid) {
  static const u8 iid[16] = {0x19, 0x05, 0xF6, 0x94, 0x50, 0x28, 0x24, 0x49,
                             0xAA, 0x5A, 0xD1, 0x5E, 0x84, 0x86, 0x80, 0x39};
  return guid_eq(bhid, iid);
}

char lower_c(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }
int ci_compare(const std::string& a, const std::string& b) {
  const size_t n = a.size() < b.size() ? a.size() : b.size();
  for (size_t i = 0; i < n; ++i) {
    const char ca = lower_c(a[i]), cb = lower_c(b[i]);
    if (ca != cb) return ca < cb ? -1 : 1;
  }
  if (a.size() == b.size()) return 0;
  return a.size() < b.size() ? -1 : 1;
}
bool ci_equal(const std::string& a, const std::string& b) {
  return ci_compare(a, b) == 0;
}
bool is_sep_c(char c) { return c == '\\' || c == '/'; }
bool is_alpha_c(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}
bool is_absolute_drive(const std::string& p) {
  return p.size() >= 2 && is_alpha_c(p[0]) && p[1] == ':' &&
         (p.size() == 2 || is_sep_c(p[2]));
}

// Lexical normalization: backslash separators, collapse repeats, resolve
// "." / ".." without touching the filesystem, no trailing separator except
// a drive root ("C:\"). Drive-relative "C:foo" becomes "C:\foo" (no
// per-drive current directory is modeled).
std::string normalize_path(const std::string& in) {
  std::string p = in;
  for (char& c : p)
    if (c == '/') c = '\\';
  std::string root;
  size_t pos = 0;
  if (p.size() >= 2 && is_alpha_c(p[0]) && p[1] == ':') {
    root = p.substr(0, 2) + "\\";
    pos = 2;
    while (pos < p.size() && p[pos] == '\\') ++pos;
  } else if (!p.empty() && p[0] == '\\') {
    root = "\\";
    while (pos < p.size() && p[pos] == '\\') ++pos;
  }
  std::vector<std::string> parts;
  while (pos < p.size()) {
    size_t next = p.find('\\', pos);
    if (next == std::string::npos) next = p.size();
    const std::string part = p.substr(pos, next - pos);
    if (part == "..") {
      if (!parts.empty()) parts.pop_back();
    } else if (!part.empty() && part != ".") {
      parts.push_back(part);
    }
    pos = next + 1;
  }
  std::string out = root;
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i) out += '\\';
    out += parts[i];
  }
  return out;
}

std::string path_basename(const std::string& p) {
  const std::string t = normalize_path(p);
  if (t.size() == 3 && t[1] == ':') return t;  // drive root
  const size_t pos = t.find_last_of('\\');
  return pos == std::string::npos ? t : t.substr(pos + 1);
}
std::string path_parent(const std::string& p) {
  const std::string t = normalize_path(p);
  if (t.size() <= 3 && t.size() >= 2 && t[1] == ':') return "";
  const size_t pos = t.find_last_of('\\');
  if (pos == std::string::npos) return "";
  if (pos == 2 && t[1] == ':') return t.substr(0, 3);
  return t.substr(0, pos);
}
std::string join_path(const std::string& dir, const std::string& name) {
  if (dir.empty()) return normalize_path(name);
  if (is_absolute_drive(name)) return normalize_path(name);
  std::string n = name;
  while (!n.empty() && is_sep_c(n[0])) n.erase(0, 1);
  std::string d = normalize_path(dir);
  if (!d.empty() && d.back() != '\\') d += '\\';
  return normalize_path(d + n);
}

bool guest_stat(const std::string& guest, bool* is_dir, bool* readonly) {
  std::string host;
  if (!fileop::resolve_guest(guest, host)) return false;
  return shfi_stat(host.c_str(), is_dir, readonly);
}
bool sfgao_for_path(const std::string& guest, u32* out) {
  bool is_dir = false, readonly = false;
  if (!guest_stat(guest, &is_dir, &readonly)) return false;
  u32 a = SFGAO_FILESYSTEM | SFGAO_CANCOPY | SFGAO_CANMOVE |
          SFGAO_CANRENAME | SFGAO_CANDELETE | SFGAO_CANLINK;
  if (is_dir) {
    a |= SFGAO_FOLDER | SFGAO_STORAGE | SFGAO_STORAGEANCESTOR |
         SFGAO_FILESYSANCESTOR | SFGAO_BROWSABLE | SFGAO_DROPTARGET;
  } else {
    a |= SFGAO_STREAM;
  }
  if (readonly) a |= SFGAO_READONLY;
  *out = a;
  return true;
}

// Virtual CSIDL folders (the set SHGetFolderLocation mints CSIDL PIDLs for).
struct virtual_folder {
  u32 csidl;
  const char* name;
  const char* clsid;  // parsing-name form "::{CLSID}"
};
const virtual_folder k_virtual[] = {
    {0x0000, "Desktop", "{00021400-0000-0000-C000-000000000046}"},
    {0x0001, "Internet Explorer", "{871C5380-42A0-1069-A2EA-08002B30309D}"},
    {0x0003, "Control Panel", "{21EC2020-3AEA-1069-A2DD-08002B30309D}"},
    {0x0004, "Printers", "{2227A280-3AEA-1069-A2DE-08002B30309D}"},
    {0x000A, "Recycle Bin", "{645FF040-5081-101B-9F08-00AA002F954E}"},
    {0x0011, "This PC", "{20D04FE0-3AEA-1069-A2D8-08002B30309D}"},
    {0x0012, "Network", "{208D2C60-3AEA-1069-A2D7-08002B30309D}"},
    {0x0031, "Network Connections",
     "{992CFFA0-F557-101A-88EC-00DD010CCC48}"},
};
const virtual_folder* virtual_by_csidl(u32 csidl) {
  for (const virtual_folder& v : k_virtual)
    if (v.csidl == (csidl & 0xFF)) return &v;
  return nullptr;
}
const virtual_folder* virtual_by_clsid(const std::string& clsid) {
  for (const virtual_folder& v : k_virtual)
    if (ci_equal(clsid, v.clsid)) return &v;
  return nullptr;
}
u32 sfgao_for_virtual(u32 csidl) {
  (void)csidl;
  return SFGAO_FOLDER | SFGAO_BROWSABLE | SFGAO_CANLINK;
}

std::string expand_env(const std::string& in) {
  std::string out;
  for (size_t i = 0; i < in.size();) {
    if (in[i] == '%') {
      const size_t end = in.find('%', i + 1);
      if (end != std::string::npos && end > i + 1 && end - i < 128) {
        const std::string var = in.substr(i + 1, end - i - 1);
        char val[k_max_path];
        if (lookup_msix_env(var.c_str(), val, sizeof(val))) {
          out += val;
          i = end + 1;
          continue;
        }
      }
    }
    out.push_back(in[i++]);
  }
  return out;
}

// "shell:Name" / "shell:Name\sub" known-folder parsing names.
bool shell_uri_base(const std::string& name, std::string* base,
                    std::string* rest) {
  struct entry { const char* name; u32 csidl; const char* path; };
  static const entry table[] = {
      {"Desktop", 0x0010, nullptr},
      {"Documents", 0x0005, nullptr},
      {"MyDocuments", 0x0005, nullptr},
      {"Personal", 0x0005, nullptr},
      {"Downloads", 0, "C:\\users\\player\\Downloads"},
      {"Pictures", 0x0027, nullptr},
      {"MyPictures", 0x0027, nullptr},
      {"Music", 0x000D, nullptr},
      {"MyMusic", 0x000D, nullptr},
      {"Videos", 0x000E, nullptr},
      {"MyVideo", 0x000E, nullptr},
      {"AppData", 0x001A, nullptr},
      {"LocalAppData", 0x001C, nullptr},
      {"Profile", 0x0028, nullptr},
      {"UserProfile", 0x0028, nullptr},
      {"SavedGames", 0, "C:\\users\\player\\Saved Games"},
      {"ProgramFiles", 0x0026, nullptr},
      {"ProgramFilesX86", 0x002A, nullptr},
      {"Windows", 0x0024, nullptr},
      {"System", 0x0025, nullptr},
      {"Recent", 0x0008, nullptr},
      {"SendTo", 0x0009, nullptr},
      {"StartMenu", 0x000B, nullptr},
      {"Programs", 0x0002, nullptr},
      {"Startup", 0x0007, nullptr},
      {"Favorites", 0x0006, nullptr},
      {"History", 0x0022, nullptr},
      {"Cookies", 0x0021, nullptr},
      {"Cache", 0x0020, nullptr},
      {"CommonAppData", 0x0023, nullptr},
      {"ProgramData", 0x0023, nullptr},
      {"Public", 0, "C:\\Users\\Public"},
      {"CommonDocuments", 0x002E, nullptr},
      {"CommonDesktop", 0x0019, nullptr},
      {"Fonts", 0x0014, nullptr},
      {"Templates", 0x0015, nullptr},
  };
  const size_t sep = name.find_first_of("\\/");
  const std::string head =
      sep == std::string::npos ? name : name.substr(0, sep);
  for (const entry& e : table) {
    if (!ci_equal(head, e.name)) continue;
    if (e.path) {
      *base = e.path;
    } else {
      char p8[k_max_path];
      if (csidl_path(e.csidl, p8, sizeof(p8)) != 0) return false;
      *base = p8;
    }
    *rest = sep == std::string::npos ? "" : name.substr(sep + 1);
    return true;
  }
  return false;
}

// Syntax-only parsing-name resolution. Existence is the caller's check.
int resolve_parsing_name(const std::string& raw, std::string* path,
                         u32* csidl, bool* is_virtual) {
  *is_virtual = false;
  *csidl = 0;
  std::string name = expand_env(raw);
  while (!name.empty() && (name.back() == ' ' || name.back() == '\t'))
    name.pop_back();
  if (name.empty()) return E_INVALIDARG_;
  // \\?\C:\... extended-length prefix
  if (name.size() > 4 && name[0] == '\\' && name[1] == '\\' &&
      name[2] == '?' && name[3] == '\\')
    name = name.substr(4);
  if (name.size() >= 3 && name[0] == ':' && name[1] == ':' && name[2] == '{') {
    const size_t close = name.find('}');
    if (close == std::string::npos) return E_INVALIDARG_;
    const std::string clsid = name.substr(2, close - 1);
    const virtual_folder* v = virtual_by_clsid(clsid);
    if (!v) {
      char line[256];
      snprintf(line, sizeof(line),
               "shell: parsing name %s -> E_NOTIMPL (no CLSID shell "
               "namespace extension on console)",
               name.c_str());
      log_line(line);
      return E_NOTIMPL_;
    }
    if (close + 1 < name.size()) {
      // "::{CLSID}\sub" under a virtual folder: only Desktop has a real
      // filesystem backing here.
      if (v->csidl != 0x0000) {
        log_line("shell: subpath under virtual folder -> E_NOTIMPL "
                 "(virtual folder has no filesystem backing)");
        return E_NOTIMPL_;
      }
      char p8[k_max_path];
      if (csidl_path(0x0010, p8, sizeof(p8)) != 0) return E_FAIL_;
      *path = join_path(p8, name.substr(close + 2));
      return S_OK_;
    }
    *is_virtual = true;
    *csidl = v->csidl;
    return S_OK_;
  }
  if (name.size() > 6 && ci_equal(name.substr(0, 6), "shell:")) {
    std::string base, rest;
    if (!shell_uri_base(name.substr(6), &base, &rest)) {
      char line[256];
      snprintf(line, sizeof(line),
               "shell: parsing name %s -> E_NOTIMPL (unknown shell: "
               "known-folder name)",
               name.c_str());
      log_line(line);
      return E_NOTIMPL_;
    }
    if (should_create_folder(base.c_str(), false, false))
      ensure_dir(base.c_str());
    *path = rest.empty() ? normalize_path(base) : join_path(base, rest);
    return S_OK_;
  }
  if (name.size() >= 2 && is_sep_c(name[0]) && is_sep_c(name[1])) {
    char line[256];
    snprintf(line, sizeof(line),
             "shell: parsing name %s -> E_NOTIMPL (UNC/network paths do "
             "not exist on console)",
             name.c_str());
    log_line(line);
    return E_NOTIMPL_;
  }
  if (is_absolute_drive(name) ||
      (name.size() >= 2 && is_alpha_c(name[0]) && name[1] == ':')) {
    *path = normalize_path(name);
    return S_OK_;
  }
  char line[256];
  snprintf(line, sizeof(line),
           "shell: relative parsing name %s -> E_INVALIDARG (shell bridge "
           "models no guest current directory)",
           name.c_str());
  log_line(line);
  return E_INVALIDARG_;
}

u16* alloc_wide(const std::string& utf8) {
  const std::vector<u16> wide = fileop::utf8_to_utf16_str(utf8);
  u16* out = (u16*)malloc(wide.size() * sizeof(u16));
  if (!out) return nullptr;
  memcpy(out, wide.data(), wide.size() * sizeof(u16));
  return out;
}

int display_name_for(const std::string& path, u32 csidl, bool is_virtual,
                     u32 sigdn, std::string* out) {
  if (is_virtual) {
    const virtual_folder* v = virtual_by_csidl(csidl);
    if (!v) return E_FAIL_;
    switch (sigdn) {
      case SIGDN_NORMALDISPLAY:
      case SIGDN_PARENTRELATIVE:
      case SIGDN_PARENTRELATIVEEDITING:
      case SIGDN_PARENTRELATIVEFORADDRESSBAR:
      case SIGDN_PARENTRELATIVEPARSING:
        *out = v->name;
        return S_OK_;
      case SIGDN_DESKTOPABSOLUTEPARSING:
      case SIGDN_DESKTOPABSOLUTEEDITING:
        *out = std::string("::") + v->clsid;
        return S_OK_;
      case SIGDN_FILESYSPATH:
      case SIGDN_URL:
        return E_FAIL_;  // virtual folder has no filesystem path
      default:
        return E_INVALIDARG_;
    }
  }
  switch (sigdn) {
    case SIGDN_NORMALDISPLAY:
    case SIGDN_PARENTRELATIVE:
    case SIGDN_PARENTRELATIVEEDITING:
    case SIGDN_PARENTRELATIVEFORADDRESSBAR:
    case SIGDN_PARENTRELATIVEPARSING:
      *out = path_basename(path);
      return S_OK_;
    case SIGDN_DESKTOPABSOLUTEPARSING:
    case SIGDN_DESKTOPABSOLUTEEDITING:
    case SIGDN_FILESYSPATH:
      *out = normalize_path(path);
      return S_OK_;
    case SIGDN_URL: {
      std::string p = normalize_path(path);
      for (char& c : p)
        if (c == '\\') c = '/';
      *out = "file:///" + p;
      return S_OK_;
    }
    default:
      return E_INVALIDARG_;
  }
}

std::string parsing_key(const std::string& path, u32 csidl, bool is_virtual) {
  std::string out;
  if (display_name_for(path, csidl, is_virtual,
                       SIGDN_DESKTOPABSOLUTEPARSING, &out) != S_OK_)
    return path;
  return out;
}

struct shell_item {
  void* vtbl;
  u32 magic;  // 'SHIT'
  volatile long ref;
  std::string path;  // guest path; empty when virtual
  u32 csidl;
  bool is_virtual;
};
struct shell_folder {
  void* vtbl;
  u32 magic;  // 'SHFL'
  volatile long ref;
  std::string path;  // guest folder path
  bool is_desktop;
};
constexpr u32 k_item_magic = 0x54494853;    // "SHIT"
constexpr u32 k_folder_magic = 0x4C464853;  // "SHFL"
constexpr u32 k_enum_items_magic = 0x4E454853;  // "SHEN"
constexpr u32 k_enum_idlist_magic = 0x4C454853;  // "SHEL"

shell_item* as_item(void* p) {
  if (!p) return nullptr;
  shell_item* it = (shell_item*)p;
  return it->magic == k_item_magic ? it : nullptr;
}
shell_folder* as_folder(void* p) {
  if (!p) return nullptr;
  shell_folder* f = (shell_folder*)p;
  return f->magic == k_folder_magic ? f : nullptr;
}

extern void* g_item_vtbl[8];
extern void* g_folder_vtbl[13];
extern void* g_enum_items_vtbl[7];
extern void* g_enum_idlist_vtbl[7];

int make_item(const std::string& path, u32 csidl, bool is_virtual,
              const void* riid, void** ppv) {
  if (!ppv) return E_INVALIDARG_;
  *ppv = nullptr;
  if (riid && !is_iunknown(riid) && !is_ishell_item(riid))
    return E_NOINTERFACE_;
  shell_item* it = new shell_item();
  it->vtbl = g_item_vtbl;
  it->magic = k_item_magic;
  it->ref = 1;
  it->path = is_virtual ? std::string() : normalize_path(path);
  it->csidl = csidl;
  it->is_virtual = is_virtual;
  *ppv = it;
  return S_OK_;
}
int make_folder(const std::string& path, bool is_desktop, const void* riid,
                void** ppv) {
  if (!ppv) return E_INVALIDARG_;
  *ppv = nullptr;
  if (riid && !is_iunknown(riid) && !is_ishell_folder(riid))
    return E_NOINTERFACE_;
  shell_folder* f = new shell_folder();
  f->vtbl = g_folder_vtbl;
  f->magic = k_folder_magic;
  f->ref = 1;
  f->path = normalize_path(path);
  f->is_desktop = is_desktop;
  *ppv = f;
  return S_OK_;
}

struct enum_items {
  void* vtbl;
  u32 magic;
  volatile long ref;
  std::vector<std::string> children;  // full guest paths
  size_t index;
};
struct enum_idlist {
  void* vtbl;
  u32 magic;
  volatile long ref;
  std::vector<std::string> names;  // child basenames (relative PIDLs)
  size_t index;
};

// Sorted child listing of a guest folder. Returns false when the folder
// cannot be listed (missing / not a directory / unmounted drive).
bool list_children(const std::string& guest_dir, u32 contf, bool filter,
                   std::vector<std::string>* names,
                   std::vector<bool>* is_dirs) {
  std::string host;
  if (!fileop::resolve_guest(guest_dir, host)) return false;
  bool is_dir = false, readonly = false;
  if (!shfi_stat(host.c_str(), &is_dir, &readonly) || !is_dir) return false;
  std::vector<std::string> all;
  if (!fileop::host_list_dir(host, all)) return false;
  const bool want_folders = !filter || (contf & SHCONTF_FOLDERS) ||
                            !(contf & SHCONTF_NONFOLDERS);
  const bool want_files = !filter || (contf & SHCONTF_NONFOLDERS) ||
                          !(contf & SHCONTF_FOLDERS);
  const bool want_hidden = !filter || (contf & SHCONTF_INCLUDEHIDDEN);
  std::vector<std::pair<std::string, bool>> kept;
  for (const std::string& name : all) {
    if (!want_hidden && !name.empty() && name[0] == '.') continue;
    std::string child_host = host;
    if (!child_host.empty() && child_host.back() != '/' &&
        child_host.back() != '\\')
      child_host += '/';
    child_host += name;
    bool child_dir = false, child_ro = false;
    if (!shfi_stat(child_host.c_str(), &child_dir, &child_ro)) continue;
    if (child_dir && !want_folders) continue;
    if (!child_dir && !want_files) continue;
    kept.push_back({name, child_dir});
  }
  // Deterministic order: folders first, then case-insensitive name (the
  // order Explorer presents and games' save lists expect).
  for (size_t i = 1; i < kept.size(); ++i) {
    for (size_t j = i; j > 0; --j) {
      const auto& a = kept[j - 1];
      const auto& b = kept[j];
      const bool swap = (a.second != b.second)
                            ? (!a.second && b.second)
                            : ci_compare(a.first, b.first) > 0;
      if (!swap) break;
      std::swap(kept[j - 1], kept[j]);
    }
  }
  names->clear();
  if (is_dirs) is_dirs->clear();
  for (const auto& k : kept) {
    names->push_back(k.first);
    if (is_dirs) is_dirs->push_back(k.second);
  }
  return true;
}

int make_enum_items(const std::string& guest_dir, const void* riid,
                    void** ppv) {
  if (!ppv) return E_INVALIDARG_;
  *ppv = nullptr;
  if (riid && !is_iunknown(riid) && !is_ienum_shell_items(riid))
    return E_NOINTERFACE_;
  std::vector<std::string> names;
  if (!list_children(guest_dir, 0, false, &names, nullptr)) return E_FAIL_;
  enum_items* e = new enum_items();
  e->vtbl = g_enum_items_vtbl;
  e->magic = k_enum_items_magic;
  e->ref = 1;
  e->index = 0;
  for (const std::string& n : names)
    e->children.push_back(join_path(guest_dir, n));
  *ppv = e;
  return S_OK_;
}
int make_enum_idlist(const std::string& guest_dir, u32 contf, void** ppv) {
  if (!ppv) return E_INVALIDARG_;
  *ppv = nullptr;
  std::vector<std::string> names;
  if (!list_children(guest_dir, contf, true, &names, nullptr)) return E_FAIL_;
  enum_idlist* e = new enum_idlist();
  e->vtbl = g_enum_idlist_vtbl;
  e->magic = k_enum_idlist_magic;
  e->ref = 1;
  e->index = 0;
  e->names = names;
  *ppv = e;
  return S_OK_;
}

// ---- IShellItem vtable -----------------------------------------------------
u32 TRT_GUEST_ABI item_qi(void* self, const void* riid, void** ppv) {
  if (!ppv) return (u32)E_INVALIDARG_;
  *ppv = nullptr;
  if (!riid) return (u32)E_INVALIDARG_;
  if (is_iunknown(riid) || is_ishell_item(riid)) {
    shell_item* it = (shell_item*)self;
    __sync_add_and_fetch(&it->ref, 1);
    *ppv = self;
    return 0;
  }
  return (u32)E_NOINTERFACE_;
}
u32 TRT_GUEST_ABI item_addref(void* self) {
  return (u32)__sync_add_and_fetch(&((shell_item*)self)->ref, 1);
}
u32 TRT_GUEST_ABI item_release(void* self) {
  shell_item* it = (shell_item*)self;
  const long r = __sync_sub_and_fetch(&it->ref, 1);
  if (r == 0) delete it;
  return (u32)(r < 0 ? 0 : r);
}
int TRT_GUEST_ABI item_bind_to_handler(void* self, void* /*pbc*/,
                                       const void* bhid, const void* riid,
                                       void** ppv) {
  if (!ppv) return E_INVALIDARG_;
  *ppv = nullptr;
  shell_item* it = (shell_item*)self;
  if (is_bhid_sfobject(bhid)) {
    if (it->is_virtual) {
      if (it->csidl == 0x0000) {  // Desktop folder object
        char p8[k_max_path];
        if (csidl_path(0x0010, p8, sizeof(p8)) != 0) return E_FAIL_;
        return make_folder(p8, true, riid, ppv);
      }
      log_line("shell: BindToHandler(BHID_SFObject) on virtual folder -> "
               "E_NOTIMPL (no shell folder object for it on console)");
      return E_NOTIMPL_;
    }
    bool is_dir = false, readonly = false;
    if (!guest_stat(it->path, &is_dir, &readonly)) return HR_FILE_NOT_FOUND;
    if (!is_dir) {
      log_line("shell: BindToHandler(BHID_SFObject) on a file -> E_FAIL");
      return E_FAIL_;
    }
    if (riid && is_ishell_item(riid)) return make_item(it->path, 0, false, riid, ppv);
    return make_folder(it->path, false, riid, ppv);
  }
  if (is_bhid_enum_items(bhid)) {
    std::string dir;
    if (it->is_virtual) {
      if (it->csidl != 0x0000) {
        log_line("shell: BindToHandler(BHID_EnumItems) on virtual folder "
                 "-> E_NOTIMPL (nothing to enumerate)");
        return E_NOTIMPL_;
      }
      char p8[k_max_path];
      if (csidl_path(0x0010, p8, sizeof(p8)) != 0) return E_FAIL_;
      dir = p8;
    } else {
      bool is_dir = false, readonly = false;
      if (!guest_stat(it->path, &is_dir, &readonly))
        return HR_FILE_NOT_FOUND;
      if (!is_dir) {
        log_line("shell: BindToHandler(BHID_EnumItems) on a file -> E_FAIL");
        return E_FAIL_;
      }
      dir = it->path;
    }
    return make_enum_items(dir, riid, ppv);
  }
  u32 bhid0 = 0;
  if (bhid) memcpy(&bhid0, bhid, 4);
  char line[192];
  snprintf(line, sizeof(line),
           "shell: BindToHandler BHID %08x... -> E_NOINTERFACE "
           "(handler not modeled on console)",
           bhid0);
  log_line(line);
  return E_NOINTERFACE_;
}
int TRT_GUEST_ABI item_get_parent(void* self, void** ppv) {
  if (!ppv) return E_INVALIDARG_;
  *ppv = nullptr;
  shell_item* it = (shell_item*)self;
  if (it->is_virtual) {
    if (it->csidl == 0x0000) return E_FAIL_;  // Desktop has no parent
    return make_item("", 0x0000, true, nullptr, ppv);
  }
  const std::string parent = path_parent(it->path);
  if (parent.empty()) {
    // Drive root: parent is This PC.
    return make_item("", 0x0011, true, nullptr, ppv);
  }
  return make_item(parent, 0, false, nullptr, ppv);
}
int TRT_GUEST_ABI item_get_display_name(void* self, u32 sigdn, u16** name) {
  if (!name) return E_INVALIDARG_;
  *name = nullptr;
  shell_item* it = (shell_item*)self;
  std::string out;
  const int hr = display_name_for(it->path, it->csidl, it->is_virtual, sigdn,
                                  &out);
  if (hr != S_OK_) return hr;
  *name = alloc_wide(out);
  return *name ? S_OK_ : HR_OOM;
}
int TRT_GUEST_ABI item_get_attributes(void* self, u32 mask, u32* attrs) {
  if (!attrs) return E_INVALIDARG_;
  *attrs = 0;
  shell_item* it = (shell_item*)self;
  u32 all = 0;
  if (it->is_virtual) {
    all = sfgao_for_virtual(it->csidl);
  } else if (!sfgao_for_path(it->path, &all)) {
    return HR_FILE_NOT_FOUND;
  }
  *attrs = all & mask;
  return S_OK_;
}
int TRT_GUEST_ABI item_compare(void* self, void* other, u32 /*hint*/,
                               int* order) {
  if (!order) return E_INVALIDARG_;
  *order = 0;
  if (!other) return E_INVALIDARG_;
  shell_item* it = (shell_item*)self;
  std::string other_key;
  if (shell_item* o = as_item(other)) {
    other_key = parsing_key(o->path, o->csidl, o->is_virtual);
  } else {
    // Foreign IShellItem: ask it for its parsing name through its vtable
    // (slot 5 = GetDisplayName).
    void** vt = *(void***)other;
    typedef int(TRT_GUEST_ABI * get_name_fn)(void*, u32, u16**);
    u16* wide = nullptr;
    const int hr = ((get_name_fn)vt[5])(
        other, SIGDN_DESKTOPABSOLUTEPARSING, &wide);
    if (hr != S_OK_ || !wide) return E_INVALIDARG_;
    char buf[1024];
    const int conv = trt_utf16_to_utf8(wide, buf, sizeof(buf));
    free(wide);
    if (conv != 0) return E_INVALIDARG_;
    other_key = buf;
  }
  const std::string self_key =
      parsing_key(it->path, it->csidl, it->is_virtual);
  const int c = ci_compare(normalize_path(self_key),
                           normalize_path(other_key));
  *order = c < 0 ? -1 : (c > 0 ? 1 : 0);
  return c == 0 ? S_OK_ : S_FALSE_;
}
void* g_item_vtbl[8] = {(void*)&item_qi,
                        (void*)&item_addref,
                        (void*)&item_release,
                        (void*)&item_bind_to_handler,
                        (void*)&item_get_parent,
                        (void*)&item_get_display_name,
                        (void*)&item_get_attributes,
                        (void*)&item_compare};

// ---- IShellFolder vtable (path-backed; desktop uses the wrappers below) ---
// Decode a (possibly relative) child PIDL against a folder path.
bool folder_child_path(const std::string& folder, const void* pidl,
                       std::string* out, u32* csidl, bool* is_virtual) {
  *is_virtual = false;
  *csidl = 0;
  if (!pidl) return false;
  const u8* p = (const u8*)pidl;
  u16 cb = 0;
  memcpy(&cb, p, 2);
  if (cb >= 3 && p[2] == k_pidl_csidl && shell_ILGetSize(pidl) == cb + 2) {
    memcpy(csidl, p + 3, 4);
    *is_virtual = true;
    return true;
  }
  char p8[1024];
  if (pidl_to_path(pidl, p8, sizeof(p8)) != 0) return false;
  if (is_absolute_drive(p8))
    *out = normalize_path(p8);
  else
    *out = join_path(folder, p8);
  return true;
}

int folder_parse_impl(const std::string& folder, const u16* name,
                      u32* eaten, void** ppidl, u32* attrs) {
  if (!name || !ppidl) return E_INVALIDARG_;
  *ppidl = nullptr;
  char buf[1024];
  if (trt_utf16_to_utf8(name, buf, sizeof(buf)) != 0) return E_INVALIDARG_;
  u32 name_len = 0;
  while (name[name_len]) ++name_len;
  std::string path;
  u32 csidl = 0;
  bool is_virtual = false;
  const std::string raw = buf;
  int hr;
  if (is_absolute_drive(raw) ||
      (raw.size() >= 2 && is_alpha_c(raw[0]) && raw[1] == ':') ||
      (raw.size() >= 3 && raw[0] == ':' && raw[1] == ':') ||
      (raw.size() > 6 && ci_equal(raw.substr(0, 6), "shell:")) ||
      (raw.size() >= 2 && is_sep_c(raw[0]) && is_sep_c(raw[1]))) {
    hr = resolve_parsing_name(raw, &path, &csidl, &is_virtual);
    if (hr != S_OK_) return hr;
  } else {
    path = join_path(folder, raw);
  }
  // Lexical PIDL minting (see section header): existence is not enforced
  // here, but attributes are truthful -- 0 when the target is missing.
  *ppidl = is_virtual ? pidl_from_csidl(csidl) : pidl_from_path(path.c_str());
  if (!*ppidl) return HR_OOM;
  if (eaten) *eaten = name_len;
  if (attrs) {
    u32 all = 0;
    if (is_virtual)
      all = sfgao_for_virtual(csidl);
    else
      sfgao_for_path(path, &all);
    *attrs = all & *attrs;
  }
  return S_OK_;
}
int folder_bind_impl(const std::string& folder, const void* pidl,
                     const void* riid, void** ppv) {
  if (!ppv) return E_INVALIDARG_;
  *ppv = nullptr;
  std::string path;
  u32 csidl = 0;
  bool is_virtual = false;
  if (!folder_child_path(folder, pidl, &path, &csidl, &is_virtual))
    return E_INVALIDARG_;
  if (riid && is_ishell_item(riid))
    return make_item(path, csidl, is_virtual, riid, ppv);
  if (is_virtual) {
    if (csidl == 0x0000) {
      char p8[k_max_path];
      if (csidl_path(0x0010, p8, sizeof(p8)) != 0) return E_FAIL_;
      return make_folder(p8, true, riid, ppv);
    }
    log_line("shell: IShellFolder::BindToObject on virtual folder -> "
             "E_NOTIMPL (no shell folder object for it on console)");
    return E_NOTIMPL_;
  }
  bool is_dir = false, readonly = false;
  if (!guest_stat(path, &is_dir, &readonly)) return HR_FILE_NOT_FOUND;
  if (!is_dir) return E_FAIL_;
  return make_folder(path, false, riid, ppv);
}
int folder_attrs_impl(const std::string& folder, u32 cidl,
                      const void** apidl, u32* attrs) {
  if (!attrs) return E_INVALIDARG_;
  const u32 mask = *attrs;
  u32 result = 0xFFFFFFFFu;
  if (cidl == 0) {
    if (!sfgao_for_path(folder, &result)) result = 0;
  } else {
    if (!apidl) return E_INVALIDARG_;
    for (u32 i = 0; i < cidl; ++i) {
      std::string path;
      u32 csidl = 0;
      bool is_virtual = false;
      u32 one = 0;
      if (folder_child_path(folder, apidl[i], &path, &csidl, &is_virtual)) {
        if (is_virtual)
          one = sfgao_for_virtual(csidl);
        else
          sfgao_for_path(path, &one);
      }
      result &= one;
    }
  }
  *attrs = result & mask;
  return S_OK_;
}
int folder_display_impl(const std::string& folder, const void* pidl,
                        u32 flags, void* strret) {
  if (!strret) return E_INVALIDARG_;
  std::string path;
  u32 csidl = 0;
  bool is_virtual = false;
  if (!folder_child_path(folder, pidl, &path, &csidl, &is_virtual))
    return E_INVALIDARG_;
  std::string out;
  if (is_virtual) {
    const int hr = display_name_for("", csidl, true,
                                    (flags & SHGDN_FORPARSING)
                                        ? SIGDN_DESKTOPABSOLUTEPARSING
                                        : SIGDN_NORMALDISPLAY,
                                    &out);
    if (hr != S_OK_) return hr;
  } else if (flags & SHGDN_INFOLDER) {
    out = path_basename(path);
  } else {
    out = normalize_path(path);
  }
  u16* wide = alloc_wide(out);
  if (!wide) return HR_OOM;
  u8* sr = (u8*)strret;  // STRRET: u32 uType, padding, union ptr at +8
  const u32 strret_wstr = 0;
  memcpy(sr, &strret_wstr, 4);
  memcpy(sr + 8, &wide, sizeof(wide));
  return S_OK_;
}
int folder_set_name_impl(const std::string& folder, const void* pidl,
                         const u16* name, u32 /*flags*/, void** ppidl) {
  if (ppidl) *ppidl = nullptr;
  if (!name) return E_INVALIDARG_;
  std::string path;
  u32 csidl = 0;
  bool is_virtual = false;
  if (!folder_child_path(folder, pidl, &path, &csidl, &is_virtual) ||
      is_virtual)
    return E_INVALIDARG_;
  char buf[512];
  if (trt_utf16_to_utf8(name, buf, sizeof(buf)) != 0) return E_INVALIDARG_;
  const std::string new_name = buf;
  if (new_name.empty() || new_name.find_first_of("\\/") != std::string::npos)
    return E_INVALIDARG_;
  const std::string dest = join_path(path_parent(path), new_name);
  std::string host_src, host_dest;
  if (!fileop::resolve_guest(path, host_src) ||
      !fileop::resolve_guest(dest, host_dest))
    return HR_PATH_NOT_FOUND;
  bool is_dir = false, readonly = false;
  if (!shfi_stat(host_src.c_str(), &is_dir, &readonly))
    return HR_FILE_NOT_FOUND;
  if (shfi_stat(host_dest.c_str(), &is_dir, &readonly))
    return HR_ALREADY_EXISTS;
  if (rename(host_src.c_str(), host_dest.c_str()) != 0) return E_FAIL_;
  if (ppidl) {
    *ppidl = pidl_from_path(new_name.c_str());
    if (!*ppidl) return HR_OOM;
  }
  return S_OK_;
}

int folder_compare_impl(const std::string& folder, const void* a,
                        const void* b) {
  std::string pa, pb;
  u32 ca = 0, cb = 0;
  bool va = false, vb = false;
  if (!folder_child_path(folder, a, &pa, &ca, &va) ||
      !folder_child_path(folder, b, &pb, &cb, &vb))
    return E_INVALIDARG_;
  const int c = ci_compare(parsing_key(pa, ca, va), parsing_key(pb, cb, vb));
  if (c == 0) return S_OK_;
  return c < 0 ? 0x0000FFFF : 0x00000001;  // sign in HRESULT code field
}
u32 TRT_GUEST_ABI folder_qi(void* self, const void* riid, void** ppv) {
  if (!ppv) return (u32)E_INVALIDARG_;
  *ppv = nullptr;
  if (!riid) return (u32)E_INVALIDARG_;
  if (is_iunknown(riid) || is_ishell_folder(riid)) {
    __sync_add_and_fetch(&((shell_folder*)self)->ref, 1);
    *ppv = self;
    return 0;
  }
  return (u32)E_NOINTERFACE_;
}
u32 TRT_GUEST_ABI folder_addref(void* self) {
  return (u32)__sync_add_and_fetch(&((shell_folder*)self)->ref, 1);
}
u32 TRT_GUEST_ABI folder_release(void* self) {
  shell_folder* f = (shell_folder*)self;
  const long r = __sync_sub_and_fetch(&f->ref, 1);
  if (r == 0) delete f;
  return (u32)(r < 0 ? 0 : r);
}
int TRT_GUEST_ABI folder_parse(void* self, void*, void*, const u16* name,
                               u32* eaten, void** ppidl, u32* attrs) {
  return folder_parse_impl(((shell_folder*)self)->path, name, eaten, ppidl,
                           attrs);
}
int TRT_GUEST_ABI folder_enum(void* self, void*, u32 flags, void** ppenum) {
  if (!ppenum) return E_INVALIDARG_;
  *ppenum = nullptr;
  return make_enum_idlist(((shell_folder*)self)->path, flags, ppenum);
}
int TRT_GUEST_ABI folder_bind(void* self, const void* pidl, void*,
                              const void* riid, void** ppv) {
  return folder_bind_impl(((shell_folder*)self)->path, pidl, riid, ppv);
}
int TRT_GUEST_ABI folder_compare(void* self, i64, const void* a,
                                 const void* b) {
  return folder_compare_impl(((shell_folder*)self)->path, a, b);
}
int TRT_GUEST_ABI folder_view(void*, void*, const void*, void** ppv) {
  if (ppv) *ppv = nullptr;
  return E_NOINTERFACE_;  // no Explorer view on console
}
int TRT_GUEST_ABI folder_attrs(void* self, u32 cidl, const void** apidl,
                               u32* attrs) {
  return folder_attrs_impl(((shell_folder*)self)->path, cidl, apidl, attrs);
}
int TRT_GUEST_ABI folder_ui_object(void*, void*, u32, const void**,
                                   const void*, u32*, void** ppv) {
  if (ppv) *ppv = nullptr;
  log_line("shell: IShellFolder::GetUIObjectOf -> E_NOINTERFACE "
           "(no Explorer UI objects on console)");
  return E_NOINTERFACE_;
}
int TRT_GUEST_ABI folder_display(void* self, const void* pidl, u32 flags,
                                 void* strret) {
  return folder_display_impl(((shell_folder*)self)->path, pidl, flags, strret);
}
int TRT_GUEST_ABI folder_set_name(void* self, void*, const void* pidl,
                                  const u16* name, u32 flags, void** ppidl) {
  return folder_set_name_impl(((shell_folder*)self)->path, pidl, name, flags,
                              ppidl);
}
void* g_folder_vtbl[13] = {(void*)&folder_qi,
                           (void*)&folder_addref,
                           (void*)&folder_release,
                           (void*)&folder_parse,
                           (void*)&folder_enum,
                           (void*)&folder_bind,
                           (void*)&folder_bind,  // BindToStorage: same subset
                           (void*)&folder_compare,
                           (void*)&folder_view,
                           (void*)&folder_attrs,
                           (void*)&folder_ui_object,
                           (void*)&folder_display,
                           (void*)&folder_set_name};

// ---- IEnumShellItems / IEnumIDList vtables ---------------------------------
u32 TRT_GUEST_ABI enum_items_qi(void* self, const void* riid, void** ppv) {
  if (!ppv) return (u32)E_INVALIDARG_;
  *ppv = nullptr;
  if (!riid) return (u32)E_INVALIDARG_;
  if (is_iunknown(riid) || is_ienum_shell_items(riid)) {
    __sync_add_and_fetch(&((enum_items*)self)->ref, 1);
    *ppv = self;
    return 0;
  }
  return (u32)E_NOINTERFACE_;
}
u32 TRT_GUEST_ABI enum_items_addref(void* self) {
  return (u32)__sync_add_and_fetch(&((enum_items*)self)->ref, 1);
}
u32 TRT_GUEST_ABI enum_items_release(void* self) {
  enum_items* e = (enum_items*)self;
  const long r = __sync_sub_and_fetch(&e->ref, 1);
  if (r == 0) delete e;
  return (u32)(r < 0 ? 0 : r);
}
int TRT_GUEST_ABI enum_items_next(void* self, u32 celt, void** rgelt,
                                  u32* fetched) {
  if (!rgelt) return E_INVALIDARG_;
  enum_items* e = (enum_items*)self;
  u32 n = 0;
  while (n < celt && e->index < e->children.size()) {
    void* item = nullptr;
    if (make_item(e->children[e->index], 0, false, nullptr, &item) != S_OK_)
      break;
    rgelt[n++] = item;
    ++e->index;
  }
  if (fetched) *fetched = n;
  return n == celt ? S_OK_ : S_FALSE_;
}
int TRT_GUEST_ABI enum_items_skip(void* self, u32 celt) {
  enum_items* e = (enum_items*)self;
  const size_t avail = e->children.size() - e->index;
  if (celt > avail) {
    e->index = e->children.size();
    return S_FALSE_;
  }
  e->index += celt;
  return S_OK_;
}
int TRT_GUEST_ABI enum_items_reset(void* self) {
  ((enum_items*)self)->index = 0;
  return S_OK_;
}
int TRT_GUEST_ABI enum_items_clone(void* self, void** ppv) {
  if (!ppv) return E_INVALIDARG_;
  *ppv = nullptr;
  enum_items* src = (enum_items*)self;
  enum_items* e = new enum_items();
  e->vtbl = g_enum_items_vtbl;
  e->magic = k_enum_items_magic;
  e->ref = 1;
  e->children = src->children;
  e->index = src->index;
  *ppv = e;
  return S_OK_;
}
void* g_enum_items_vtbl[7] = {(void*)&enum_items_qi,
                              (void*)&enum_items_addref,
                              (void*)&enum_items_release,
                              (void*)&enum_items_next,
                              (void*)&enum_items_skip,
                              (void*)&enum_items_reset,
                              (void*)&enum_items_clone};

u32 TRT_GUEST_ABI enum_idlist_qi(void* self, const void* riid, void** ppv) {
  if (!ppv) return (u32)E_INVALIDARG_;
  *ppv = nullptr;
  if (!riid) return (u32)E_INVALIDARG_;
  if (is_iunknown(riid) || is_ienum_idlist(riid)) {
    __sync_add_and_fetch(&((enum_idlist*)self)->ref, 1);
    *ppv = self;
    return 0;
  }
  return (u32)E_NOINTERFACE_;
}
u32 TRT_GUEST_ABI enum_idlist_addref(void* self) {
  return (u32)__sync_add_and_fetch(&((enum_idlist*)self)->ref, 1);
}
u32 TRT_GUEST_ABI enum_idlist_release(void* self) {
  enum_idlist* e = (enum_idlist*)self;
  const long r = __sync_sub_and_fetch(&e->ref, 1);
  if (r == 0) delete e;
  return (u32)(r < 0 ? 0 : r);
}
int TRT_GUEST_ABI enum_idlist_next(void* self, u32 celt, void** rgelt,
                                   u32* fetched) {
  if (!rgelt) return E_INVALIDARG_;
  enum_idlist* e = (enum_idlist*)self;
  u32 n = 0;
  while (n < celt && e->index < e->names.size()) {
    void* pidl = pidl_from_path(e->names[e->index].c_str());
    if (!pidl) break;
    rgelt[n++] = pidl;
    ++e->index;
  }
  if (fetched) *fetched = n;
  return n == celt ? S_OK_ : S_FALSE_;
}
int TRT_GUEST_ABI enum_idlist_skip(void* self, u32 celt) {
  enum_idlist* e = (enum_idlist*)self;
  const size_t avail = e->names.size() - e->index;
  if (celt > avail) {
    e->index = e->names.size();
    return S_FALSE_;
  }
  e->index += celt;
  return S_OK_;
}
int TRT_GUEST_ABI enum_idlist_reset(void* self) {
  ((enum_idlist*)self)->index = 0;
  return S_OK_;
}
int TRT_GUEST_ABI enum_idlist_clone(void* self, void** ppv) {
  if (!ppv) return E_INVALIDARG_;
  *ppv = nullptr;
  enum_idlist* src = (enum_idlist*)self;
  enum_idlist* e = new enum_idlist();
  e->vtbl = g_enum_idlist_vtbl;
  e->magic = k_enum_idlist_magic;
  e->ref = 1;
  e->names = src->names;
  e->index = src->index;
  *ppv = e;
  return S_OK_;
}
void* g_enum_idlist_vtbl[7] = {(void*)&enum_idlist_qi,
                               (void*)&enum_idlist_addref,
                               (void*)&enum_idlist_release,
                               (void*)&enum_idlist_next,
                               (void*)&enum_idlist_skip,
                               (void*)&enum_idlist_reset,
                               (void*)&enum_idlist_clone};

// Existence gate shared by the parsing-name creators.
int check_exists(const std::string& path, bool is_virtual) {
  if (is_virtual) return S_OK_;
  std::string host;
  if (!fileop::resolve_guest(path, host)) return HR_PATH_NOT_FOUND;
  bool is_dir = false, readonly = false;
  if (!shfi_stat(host.c_str(), &is_dir, &readonly)) {
    char line[320];
    snprintf(line, sizeof(line),
             "shell: parsing name %s -> ERROR_FILE_NOT_FOUND "
             "(target does not exist in the VFS)",
             path.c_str());
    log_line(line);
    return HR_FILE_NOT_FOUND;
  }
  return S_OK_;
}

}  // namespace shellitem

int TRT_GUEST_ABI shell_SHCreateItemFromParsingName(const u16* path, void* pbc,
                                                   const void* riid,
                                                   void** ppv) {
  (void)pbc;  // bind-context parse options are not modeled
  if (!ppv) return E_INVALIDARG_;
  *ppv = nullptr;
  if (!path || !path[0]) return E_INVALIDARG_;
  char buf[1024];
  if (trt_utf16_to_utf8(path, buf, sizeof(buf)) != 0) return E_INVALIDARG_;
  std::string guest;
  u32 csidl = 0;
  bool is_virtual = false;
  const int hr =
      shellitem::resolve_parsing_name(buf, &guest, &csidl, &is_virtual);
  if (hr != S_OK_) return hr;
  const int exists = shellitem::check_exists(guest, is_virtual);
  if (exists != S_OK_) return exists;
  return shellitem::make_item(guest, csidl, is_virtual, riid, ppv);
}

int TRT_GUEST_ABI shell_SHCreateItemFromIDList(const void* pidl,
                                               const void* riid, void** ppv) {
  if (!ppv) return E_INVALIDARG_;
  *ppv = nullptr;
  if (!pidl) return E_INVALIDARG_;
  std::string path;
  u32 csidl = 0;
  bool is_virtual = false;
  if (!shellitem::folder_child_path("", pidl, &path, &csidl, &is_virtual))
    return E_INVALIDARG_;
  return shellitem::make_item(path, csidl, is_virtual, riid, ppv);
}

int TRT_GUEST_ABI shell_SHCreateItemInKnownFolder(const u8* rfid, u32 flags,
                                                  const u16* name,
                                                  const void* riid,
                                                  void** ppv) {
  if (!ppv) return E_INVALIDARG_;
  *ppv = nullptr;
  if (!rfid) return E_INVALIDARG_;
  char p8[k_max_path];
  if (knownfolder_path(rfid, p8, sizeof(p8)) != 0) {
    log_line("shell: SHCreateItemInKnownFolder unknown FOLDERID -> E_FAIL");
    return E_FAIL_;
  }
  // KF_FLAG_CREATE 0x8000, KF_FLAG_DEFAULT_PATH 0x400 (same rule as
  // SHGetKnownFolderPath).
  if (should_create_folder(p8, (flags & 0x8000u) != 0,
                           (flags & 0x0400u) != 0))
    ensure_dir(p8);
  std::string guest = p8;
  if (name && name[0]) {
    char buf[512];
    if (trt_utf16_to_utf8(name, buf, sizeof(buf)) != 0) return E_INVALIDARG_;
    guest = shellitem::join_path(guest, buf);
  }
  const int exists = shellitem::check_exists(guest, false);
  if (exists != S_OK_) return exists;
  return shellitem::make_item(guest, 0, false, riid, ppv);
}

int TRT_GUEST_ABI shell_SHCreateItemFromRelativeName(void* parent,
                                                     const u16* name,
                                                     void* pbc,
                                                     const void* riid,
                                                     void** ppv) {
  (void)pbc;
  if (!ppv) return E_INVALIDARG_;
  *ppv = nullptr;
  if (!parent || !name || !name[0]) return E_INVALIDARG_;
  char buf[512];
  if (trt_utf16_to_utf8(name, buf, sizeof(buf)) != 0) return E_INVALIDARG_;
  std::string base;
  if (shellitem::shell_item* it = shellitem::as_item(parent)) {
    if (it->is_virtual) {
      if (it->csidl != 0x0000) return shellitem::E_NOTIMPL_;
      char p8[k_max_path];
      if (csidl_path(0x0010, p8, sizeof(p8)) != 0) return E_FAIL_;
      base = p8;
    } else {
      base = it->path;
    }
  } else {
    // Foreign IShellItem: ask for its filesystem path (vtable slot 5).
    void** vt = *(void***)parent;
    typedef int(TRT_GUEST_ABI * get_name_fn)(void*, u32, u16**);
    u16* wide = nullptr;
    if (((get_name_fn)vt[5])(parent, shellitem::SIGDN_FILESYSPATH, &wide) !=
            S_OK_ ||
        !wide)
      return E_INVALIDARG_;
    char pbuf[1024];
    const int conv = trt_utf16_to_utf8(wide, pbuf, sizeof(pbuf));
    free(wide);
    if (conv != 0) return E_INVALIDARG_;
    base = pbuf;
  }
  const std::string guest = shellitem::join_path(base, buf);
  const int exists = shellitem::check_exists(guest, false);
  if (exists != S_OK_) return exists;
  return shellitem::make_item(guest, 0, false, riid, ppv);
}

int TRT_GUEST_ABI shell_SHCreateShellItem(const void* pidl_parent,
                                          void* psf_parent, const void* pidl,
                                          const void* riid, void** ppv) {
  if (!ppv) return E_INVALIDARG_;
  *ppv = nullptr;
  if (!pidl) return E_INVALIDARG_;
  std::string base;
  if (pidl_parent) {
    u32 csidl = 0;
    bool is_virtual = false;
    if (!shellitem::folder_child_path("", pidl_parent, &base, &csidl,
                                      &is_virtual))
      return E_INVALIDARG_;
    if (is_virtual) {
      if (csidl != 0x0000) return shellitem::E_NOTIMPL_;
      char p8[k_max_path];
      if (csidl_path(0x0010, p8, sizeof(p8)) != 0) return E_FAIL_;
      base = p8;
    }
  } else if (shellitem::shell_folder* f = shellitem::as_folder(psf_parent)) {
    base = f->path;
  }
  std::string path;
  u32 csidl = 0;
  bool is_virtual = false;
  if (!shellitem::folder_child_path(base, pidl, &path, &csidl, &is_virtual))
    return E_INVALIDARG_;
  return shellitem::make_item(path, csidl, is_virtual, riid, ppv);
}

int TRT_GUEST_ABI shell_SHGetIDListFromObject(void* punk, void** ppidl) {
  if (!ppidl) return E_INVALIDARG_;
  *ppidl = nullptr;
  if (!punk) return E_INVALIDARG_;
  if (shellitem::shell_item* it = shellitem::as_item(punk)) {
    *ppidl = it->is_virtual ? pidl_from_csidl(it->csidl)
                            : pidl_from_path(it->path.c_str());
    return *ppidl ? S_OK_ : shellitem::HR_OOM;
  }
  if (shellitem::shell_folder* f = shellitem::as_folder(punk)) {
    *ppidl = f->is_desktop ? pidl_from_csidl(0x0000)
                           : pidl_from_path(f->path.c_str());
    return *ppidl ? S_OK_ : shellitem::HR_OOM;
  }
  log_line("shell: SHGetIDListFromObject on a foreign object -> "
           "E_NOINTERFACE (only Tiramisu shell items/folders carry PIDLs)");
  return shellitem::E_NOINTERFACE_;
}

int TRT_GUEST_ABI shell_SHParseDisplayName(const u16* name, void* pbc,
                                           void** ppidl, u32 sfgao_in,
                                           u32* sfgao_out) {
  (void)pbc;
  if (!ppidl) return E_INVALIDARG_;
  *ppidl = nullptr;
  if (sfgao_out) *sfgao_out = 0;
  if (!name || !name[0]) return E_INVALIDARG_;
  char buf[1024];
  if (trt_utf16_to_utf8(name, buf, sizeof(buf)) != 0) return E_INVALIDARG_;
  std::string guest;
  u32 csidl = 0;
  bool is_virtual = false;
  const int hr =
      shellitem::resolve_parsing_name(buf, &guest, &csidl, &is_virtual);
  if (hr != S_OK_) return hr;
  const int exists = shellitem::check_exists(guest, is_virtual);
  if (exists != S_OK_) return exists;
  *ppidl = is_virtual ? pidl_from_csidl(csidl) : pidl_from_path(guest.c_str());
  if (!*ppidl) return shellitem::HR_OOM;
  if (sfgao_out) {
    u32 all = 0;
    if (is_virtual)
      all = shellitem::sfgao_for_virtual(csidl);
    else
      shellitem::sfgao_for_path(guest, &all);
    *sfgao_out = all & sfgao_in;
  }
  return S_OK_;
}

int TRT_GUEST_ABI shell_SHGetNameFromIDList(const void* pidl, u32 sigdn,
                                            u16** name) {
  if (!name) return E_INVALIDARG_;
  *name = nullptr;
  if (!pidl) return E_INVALIDARG_;
  std::string path;
  u32 csidl = 0;
  bool is_virtual = false;
  if (!shellitem::folder_child_path("", pidl, &path, &csidl, &is_virtual))
    return E_INVALIDARG_;
  std::string out;
  const int hr =
      shellitem::display_name_for(path, csidl, is_virtual, sigdn, &out);
  if (hr != S_OK_) return hr;
  *name = shellitem::alloc_wide(out);
  return *name ? S_OK_ : shellitem::HR_OOM;
}

int TRT_GUEST_ABI shell_SHBindToParent(const void* pidl, const void* riid,
                                       void** ppv, const void** ppidl_last) {
  if (!ppv) return E_INVALIDARG_;
  *ppv = nullptr;
  if (ppidl_last) *ppidl_last = nullptr;
  if (!pidl) return E_INVALIDARG_;
  std::string path;
  u32 csidl = 0;
  bool is_virtual = false;
  if (!shellitem::folder_child_path("", pidl, &path, &csidl, &is_virtual))
    return E_INVALIDARG_;
  int hr;
  std::string last;
  if (is_virtual) {
    if (csidl == 0x0000) return E_FAIL_;  // Desktop has no parent
    char p8[k_max_path];
    if (csidl_path(0x0010, p8, sizeof(p8)) != 0) return E_FAIL_;
    hr = shellitem::make_folder(p8, true, riid, ppv);
    if (hr == S_OK_ && ppidl_last) {
      *ppidl_last = pidl_from_csidl(csidl);
      if (!*ppidl_last) hr = shellitem::HR_OOM;
    }
    return hr;
  }
  const std::string parent = shellitem::path_parent(path);
  if (parent.empty()) {
    // Drive root: parent folder is the Desktop namespace root here (This
    // PC has no IShellFolder object; see BindToHandler parking note).
    char p8[k_max_path];
    if (csidl_path(0x0010, p8, sizeof(p8)) != 0) return E_FAIL_;
    hr = shellitem::make_folder(p8, true, riid, ppv);
    last = path;
  } else {
    hr = shellitem::make_folder(parent, false, riid, ppv);
    last = shellitem::path_basename(path);
  }
  if (hr == S_OK_ && ppidl_last) {
    *ppidl_last = pidl_from_path(last.c_str());
    if (!*ppidl_last) hr = shellitem::HR_OOM;
  }
  return hr;
}

// ILAppendID: appends (or prepends) one SHITEMID. The original PIDL is
// consumed/freed, matching the documented `pidl = ILAppendID(pidl, ...)`
// usage; the returned PIDL is freed with ILFree like every PIDL here.
void* TRT_GUEST_ABI shell_ILAppendID(void* pidl, const void* pmkid,
                                     int f_append) {
  if (!pmkid) return pidl;
  u16 mk_cb = 0;
  memcpy(&mk_cb, pmkid, 2);
  if (mk_cb < 2) return pidl;
  if (!pidl) {
    u8* out = (u8*)malloc((size_t)mk_cb + 2);
    if (!out) return nullptr;
    memcpy(out, pmkid, mk_cb);
    out[mk_cb] = 0;
    out[mk_cb + 1] = 0;
    return out;
  }
  const u32 sz = shell_ILGetSize(pidl);
  const u32 prefix = sz >= 2 ? sz - 2 : 0;
  u8* out = (u8*)malloc((size_t)prefix + mk_cb + 2);
  if (!out) return nullptr;
  if (f_append) {
    if (prefix) memcpy(out, pidl, prefix);
    memcpy(out + prefix, pmkid, mk_cb);
  } else {
    memcpy(out, pmkid, mk_cb);
    if (prefix) memcpy(out + mk_cb, pidl, prefix);
  }
  out[prefix + mk_cb] = 0;
  out[prefix + mk_cb + 1] = 0;
  free(pidl);
  return out;
}

}  // namespace

extern "C" {
int TRT_STDCALL trt_GetDiskFreeSpaceExW(const u16*, u64*, u64*, u64*);
static int TRT_GUEST_ABI shell_SHGetDiskFreeSpaceExA(const char* dir, u64* avail,
                                                     u64* total, u64* free_b) {
  u16 wdir[k_max_path];
  if (dir) {
    utf8_to_utf16(dir, wdir, k_max_path);
    return trt_GetDiskFreeSpaceExW(wdir, avail, total, free_b);
  }
  return trt_GetDiskFreeSpaceExW(nullptr, avail, total, free_b);
}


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
      {"PrivateExtractIconsW", (void*)&shell_PrivateExtractIconsW},
      {"SHGetImageList", (void*)&shell_SHGetImageList},
      {"#727", (void*)&shell_SHGetImageList},
  };
  trt_module_register("shell32.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  static const trt_named_fn k_shell_only[] = {
      {"SHGetDiskFreeSpaceExW", (void*)&trt_GetDiskFreeSpaceExW},
      {"SHGetSettings", (void*)&shell_SHGetSettings},
      {"ILGetSize", (void*)&shell_ILGetSize},
      {"ILGetNext", (void*)&shell_ILGetNext},
      {"ILFindLastID", (void*)&shell_ILFindLastID},
      {"ILRemoveLastID", (void*)&shell_ILRemoveLastID},
      {"ILClone", (void*)&shell_ILClone},
      {"ILCloneFirst", (void*)&shell_ILCloneFirst},
      {"ILCombine", (void*)&shell_ILCombine},
      {"ILIsEqual", (void*)&shell_ILIsEqual},
      {"ILIsParent", (void*)&shell_ILIsParent},
      {"ILFindChild", (void*)&shell_ILFindChild},
      {"ILCreateFromPathW", (void*)&shell_ILCreateFromPathW},
      {"ILCreateFromPathA", (void*)&shell_ILCreateFromPathA},
      {"SHILCreateFromPath", (void*)&shell_SHILCreateFromPath},
      {"SHGetKnownFolderIDList", (void*)&shell_SHGetKnownFolderIDList},
      {"SHGetFolderPathAndSubDirW", (void*)&shell_SHGetFolderPathAndSubDirW},
      {"SHGetFolderPathAndSubDirA", (void*)&shell_SHGetFolderPathAndSubDirA},
      {"SHGetPathFromIDListEx", (void*)&shell_SHGetPathFromIDListEx},
      {"SHCreateDirectory", (void*)&shell_SHCreateDirectory},
      {"SHGetDiskFreeSpaceExA", (void*)&shell_SHGetDiskFreeSpaceExA},
      {"SHGetDiskFreeSpaceA", (void*)&shell_SHGetDiskFreeSpaceExA},
      {"SHAlloc", (void*)&shell_SHAlloc},
      {"SHFree", (void*)&shell_SHFree},
      {"SHFreeNameMappings", (void*)&shell_SHFreeNameMappings},
      {"IsUserAnAdmin", (void*)&shell_IsUserAnAdmin},
      {"SHRestricted", (void*)&shell_SHRestricted},
      {"DoEnvironmentSubstW", (void*)&shell_DoEnvironmentSubstW},
      {"DoEnvironmentSubstA", (void*)&shell_DoEnvironmentSubstA},
      {"FindExecutableW", (void*)&shell_FindExecutableW},
      {"FindExecutableA", (void*)&shell_FindExecutableA},
      {"SHQueryRecycleBinW", (void*)&shell_SHQueryRecycleBinW},
      {"SHQueryRecycleBinA", (void*)&shell_SHQueryRecycleBinA},
      {"SHCreateItemFromIDList", (void*)&shell_SHCreateItemFromIDList},
      {"SHCreateItemInKnownFolder", (void*)&shell_SHCreateItemInKnownFolder},
      {"SHCreateItemFromRelativeName",
       (void*)&shell_SHCreateItemFromRelativeName},
      {"SHCreateShellItem", (void*)&shell_SHCreateShellItem},
      {"SHGetIDListFromObject", (void*)&shell_SHGetIDListFromObject},
      {"SHParseDisplayName", (void*)&shell_SHParseDisplayName},
      {"SHGetNameFromIDList", (void*)&shell_SHGetNameFromIDList},
      {"SHBindToParent", (void*)&shell_SHBindToParent},
      {"ILAppendID", (void*)&shell_ILAppendID},
  };
  trt_module_register("shell32.dll", TRT_ROUTE_BUILTIN, k_shell_only,
                      (int)(sizeof(k_shell_only) / sizeof(k_shell_only[0])));
  // shfolder.dll is a thin shim onto SHGetFolderPath — same export set
  trt_module_register("shfolder.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  return 0;
}

}  // extern "C"
