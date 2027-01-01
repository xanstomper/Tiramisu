// tiramisu/src/host/dev_drive.cpp
// Xbox Dev Mode D: storage (issue #21). See dev_drive.h.
#include "dev_drive.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <cctype>
#include <string>

namespace longan {

namespace {
// D:\DevelopmentFiles is the Dev Mode "Development Files" known folder:
// the Device Portal File Explorer serves it, and a Dev Mode app can read
// and write it with plain Win32 file I/O (no broker, no special ACL).
// The games live in a TiramisuGames subfolder, mirroring the LocalState
// portal folder name so the user recognises it in the File Explorer.
constexpr char kDevDriveGames[] = "D:\\DevelopmentFiles\\TiramisuGames";
constexpr char kDevDriveIncoming[] =
    "D:\\DevelopmentFiles\\TiramisuIncoming";
#ifdef _WIN32
constexpr char kDevDriveRoot[] = "D:\\DevelopmentFiles";
#endif

bool is_path_sep(char c) { return c == '\\' || c == '/'; }

char ascii_lower(char c) {
  return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}

// Windows path comparison: ASCII case-insensitive, '\\' == '/'.
bool path_char_eq(char a, char b) {
  if (is_path_sep(a) && is_path_sep(b)) return true;
  return ascii_lower(a) == ascii_lower(b);
}
}  // namespace

std::string dev_drive_games_dir() { return std::string(kDevDriveGames); }

std::string dev_drive_incoming_dir() { return std::string(kDevDriveIncoming); }

bool under_dev_drive(const std::string& path) {
  const size_t n = sizeof(kDevDriveGames) - 1;
  if (path.size() < n) return false;
  for (size_t i = 0; i < n; ++i) {
    if (!path_char_eq(path[i], kDevDriveGames[i])) return false;
  }
  // The match must end on a path boundary: TiramisuGames2 is a sibling
  // folder, not a game under TiramisuGames. (Same rule as the under_root
  // lambda in main.cpp's rescan_games_root_only.)
  if (path.size() == n) return true;
  return is_path_sep(path[n]);
}

std::string pick_games_root(bool dev_drive_on, bool dev_drive_ok,
                            const std::string& dev_games_dir,
                            const std::string& local_games_dir) {
  if (dev_drive_on && dev_drive_ok && !dev_games_dir.empty())
    return dev_games_dir;
  return local_games_dir;
}

bool dev_drive_available() {
#ifdef _WIN32
  // Create the root and the games folder (parents first: the Device Portal
  // does not create them). CreateDirectoryA is a no-op when the directory
  // already exists. Then verify the games folder is a directory.
  CreateDirectoryA(kDevDriveRoot, nullptr);
  CreateDirectoryA(kDevDriveGames, nullptr);
  const DWORD attrs = GetFileAttributesA(kDevDriveGames);
  if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY))
    return false;
  // Prove writability with a probe file (removed immediately). A directory
  // that exists but is read-only must not be chosen as the games root.
  std::wstring probe(kDevDriveGames, kDevDriveGames + sizeof(kDevDriveGames) - 1);
  probe += L"\\.tiramisu_write_probe-" + std::to_wstring(GetCurrentProcessId()) +
           L"-" + std::to_wstring(GetTickCount64());
  HANDLE h = CreateFile2(probe.c_str(), GENERIC_WRITE, 0, CREATE_NEW, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  CloseHandle(h);
  DeleteFileW(probe.c_str());
  return true;
#else
  // No D: drive off Windows (Linux gate host). Never probe the filesystem
  // here: "D:\DevelopmentFiles\..." is a legal relative filename on Linux
  // and creating it would pollute the working directory.
  return false;
#endif
}

}  // namespace longan
