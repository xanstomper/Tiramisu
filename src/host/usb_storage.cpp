// tiramisu/src/host/usb_storage.cpp
// NTFS / exFAT / FAT32 USB & external drive auto-detection, WinRT broker
// fallback, Xbox FolderPicker integration, and background copy/extract installer.
#include "usb_storage.h"
#include "usb_volume_filter.h"

#include "dev_drive.h"
#include "game_library.h"
#include "host_log.h"
#include "ui.h"

#include <winrt/base.h>
#include <winrt/Windows.Devices.Enumeration.h>
#include <winrt/windows.devices.portable.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Storage.h>
#include <winrt/windows.storage.accesscache.h>
#include <winrt/Windows.Storage.Pickers.h>
#include <winrt/Windows.Storage.Streams.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <thread>

namespace longan {

std::string host_ws2u8(const wchar_t* w) {
  if (!w || !w[0]) return {};
  const int need = ::WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
  if (need <= 1) return {};
  std::string s((size_t)(need - 1), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), need, nullptr, nullptr);
  return s;
}

std::wstring host_u82ws(const std::string& s) {
  if (s.empty()) return {};
  const int need = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  if (need <= 0) return {};
  std::wstring w((size_t)need, L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), need);
  return w;
}

bool host_delete_dir_recursive(const std::string& path) {
  WIN32_FIND_DATAW fd{};
  HANDLE h = FindFirstFileW((host_u82ws(path) + L"\\*").c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
        continue;
      const std::string child = path + "\\" + host_ws2u8(fd.cFileName);
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        host_delete_dir_recursive(child);
      } else {
        const std::wstring wchild = host_u82ws(child);
        SetFileAttributesW(wchild.c_str(), FILE_ATTRIBUTE_NORMAL);
        DeleteFileW(wchild.c_str());
      }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  const std::wstring wpath = host_u82ws(path);
  SetFileAttributesW(wpath.c_str(), FILE_ATTRIBUTE_NORMAL);
  return RemoveDirectoryW(wpath.c_str()) != 0;
}

namespace usb_storage {
namespace {

std::string g_local_state;
std::string g_games_dir;
std::string g_package_dir;

std::vector<webxfer_storage_volume> g_external_volumes;
uint64_t g_volume_revision = 0;
std::mutex g_usb_broker_mu;
std::map<std::string, winrt::Windows::Storage::StorageFolder> g_usb_broker_folders;
std::map<std::string, winrt::Windows::Storage::StorageFile> g_usb_broker_files;
std::vector<winrt::Windows::Storage::StorageFolder> g_user_picked_folders;
winrt::Windows::Foundation::IAsyncOperation<winrt::Windows::Storage::StorageFolder>
    g_folder_picker_op{nullptr};

std::atomic<bool> g_usb_scan_running{false};
std::atomic<bool> g_usb_scan_ready{false};
std::mutex g_usb_scan_mu;
std::vector<webxfer_storage_volume> g_usb_scan_vols;
std::map<std::string, winrt::Windows::Storage::StorageFolder> g_usb_scan_folders;
std::map<std::string, winrt::Windows::Storage::StorageFile> g_usb_scan_files;
std::string g_usb_scan_broker_status = "checking";
std::string g_usb_broker_status = "checking";

std::atomic<bool> g_usb_copy_active{false};
std::atomic<uint64_t> g_usb_copy_done{0}, g_usb_copy_total{0};
std::mutex g_usb_copy_mu;
std::string g_usb_copy_label;
std::atomic<bool> g_usb_copy_needs_rescan{false};
std::string g_usb_copy_toast;

// Shelf-relevant subset of USB state for edge-triggered rescan detection.
// Excludes free_bytes, broker_readable, installed_internal, and broker_status
// so routine free-space churn or internal installs do not re-trigger rescans.
struct shelf_item_sig {
  std::string id;
  std::string name;
  std::string volume_path;
  std::string fs;
  std::string path;
  std::string kind;
  std::string exe;
  uint64_t size_bytes = 0;
  bool win32_readable = true;
  bool operator==(const shelf_item_sig&) const = default;
};

struct shelf_vol_sig {
  std::string name;
  std::string path;
  std::vector<std::string> game_roots;
  std::string label;
  std::string fs;
  uint64_t total_bytes = 0;
  bool win32_readable = true;
  std::vector<shelf_item_sig> items;
  bool operator==(const shelf_vol_sig&) const = default;
};

std::vector<shelf_vol_sig> make_shelf_sig(
    const std::vector<webxfer_storage_volume>& vols) {
  std::vector<shelf_vol_sig> out;
  out.reserve(vols.size());
  for (const auto& v : vols) {
    shelf_vol_sig sv;
    sv.name = v.name;
    sv.path = v.path;
    sv.game_roots = v.game_roots;
    sv.label = v.label;
    sv.fs = v.fs;
    sv.total_bytes = v.total_bytes;
    sv.win32_readable = v.win32_readable;
    sv.items.reserve(v.items.size());
    for (const auto& it : v.items) {
      sv.items.push_back({it.id, it.name, it.volume_path, it.fs, it.path,
                          it.kind, it.exe, it.size_bytes, it.win32_readable});
    }
    out.push_back(std::move(sv));
  }
  return out;
}

std::vector<shelf_vol_sig> g_committed_shelf_sig;
std::vector<shelf_vol_sig> g_pending_shelf_sig;
bool g_has_pending_shelf_sig = false;
int g_pending_shelf_polls = 0;
ULONGLONG g_pending_shelf_first_ms = 0;

std::string volume_key(std::string path) {
  std::replace(path.begin(), path.end(), '/', '\\');
  while (path.size() > 1 && (path.back() == '\\' || path.back() == '/'))
    path.pop_back();
  return lower_ascii(std::move(path));
}

constexpr const char* k_game_containers[] = {
    "Games", "TiramisuGames", "Tiramisu Games", "Tiramisu",
    "PC Games", "PCGames", "Downloads",
};

bool is_game_container(const std::string& low) {
  return std::any_of(std::begin(k_game_containers), std::end(k_game_containers),
                     [&](const char* name) { return lower_ascii(name) == low; });
}

bool is_reserved_usb_root_dir(const std::string& name) {
  const std::string low = lower_ascii(name);
  return low == "." || low == ".." || low == "$recycle.bin" ||
         low == "system volume information" || low == "windowsapps" ||
         low == "xbox" || low == "xboxgames" || low == "programdata" ||
         is_game_container(low) || low == "steamlibrary" || low == "__macosx";
}

bool is_game_archive_ext(const std::string& low_name, std::string* out_kind) {
  auto ends = [&](const char* ext) {
    const size_t n = strlen(ext);
    return low_name.size() > n &&
           low_name.compare(low_name.size() - n, n, ext) == 0;
  };
  if (ends(".zip")) { if (out_kind) *out_kind = "zip"; return true; }
  if (ends(".iso") || ends(".img") || ends(".bin") || ends(".cue")) {
    if (out_kind) *out_kind = "iso";
    return true;
  }
  return false;
}

bool win32_dir_readable_w(const std::string& path) {
  if (path.empty()) return false;
  std::wstring w = host_u82ws(path);
  while (!w.empty() && (w.back() == L'\\' || w.back() == L'/')) w.pop_back();
  w += L"\\*";
  WIN32_FIND_DATAW fd{};
  SetLastError(ERROR_SUCCESS);
  HANDLE h = FindFirstFileW(w.c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) { FindClose(h); return true; }
  return GetLastError() == ERROR_FILE_NOT_FOUND;
}

bool win32_file_readable_w(const std::string& path) {
  if (path.empty()) return false;
  HANDLE h = CreateFile2(host_u82ws(path).c_str(), GENERIC_READ,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         OPEN_EXISTING, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  CloseHandle(h);
  return true;
}

bool win32_dir_has_game_w(const std::string& dir, int depth, std::string* first_exe) {
  if (depth > 5 || dir.empty()) return false;
  std::wstring search = host_u82ws(dir);
  while (!search.empty() && (search.back() == L'\\' || search.back() == L'/'))
    search.pop_back();
  search += L"\\*";
  WIN32_FIND_DATAW fd{};
  HANDLE h = FindFirstFileW(search.c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return false;
  bool found = false;
  do {
    const std::string fn = host_ws2u8(fd.cFileName);
    if (fn == "." || fn == ".." || fn == "__MACOSX" ||
        (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
    const std::string full = dir + "\\" + fn;
    const std::string low = lower_ascii(fn);
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      if (low == "thirdparty" || low == "extras" || low == "prereqs") continue;
      std::string child_exe;
      if (win32_dir_has_game_w(full, depth + 1, &child_exe)) {
        if (first_exe && !child_exe.empty()) *first_exe = fn + "\\" + child_exe;
        found = true;
      }
    } else if (low.ends_with(".exe") && !is_junk_exe(fn) && win32_file_readable_w(full)) {
      if (first_exe) *first_exe = fn;
      found = true;
    } else {
      std::string kind;
      found = is_game_archive_ext(low, &kind) && kind == "iso" && win32_file_readable_w(full);
    }
  } while (!found && FindNextFileW(h, &fd));
  FindClose(h);
  return found;
}

uint64_t calc_dir_size_w(const std::string& dir, int depth = 0) {
  if (depth > 8) return 0;
  std::wstring w = host_u82ws(dir);
  while (!w.empty() && (w.back() == L'\\' || w.back() == L'/')) w.pop_back();
  w += L"\\*";
  WIN32_FIND_DATAW fd{};
  HANDLE h = FindFirstFileW(w.c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return 0;
  uint64_t total = 0;
  do {
    const std::string fn = host_ws2u8(fd.cFileName);
    if (fn == "." || fn == ".." || fn == "__MACOSX") continue;
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      total += calc_dir_size_w(dir + "\\" + fn, depth + 1);
    } else {
      total += ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  return total;
}

std::string sanitize_usb_item_name(const std::string& raw, const std::string& kind) {
  std::string stem = raw;
  if (kind == "zip" || kind == "iso") {
    const size_t dot = stem.rfind('.');
    if (dot != std::string::npos) stem.resize(dot);
  }
  std::string out;
  if (webxfer_sanitize_game_name(stem, &out)) return out;
  return "USBGame";
}

bool win32_dir_has_internal_os_markers(const std::string& path) {
  if (path.empty()) return false;
  std::wstring w = host_u82ws(path);
  while (!w.empty() && (w.back() == L'\\' || w.back() == L'/')) w.pop_back();
  w += L"\\*";
  WIN32_FIND_DATAW fd{};
  HANDLE h = FindFirstFileW(w.c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return false;
  bool found_internal = false;
  do {
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      const std::string fn = host_ws2u8(fd.cFileName);
      if (is_internal_xbox_dir_name(fn)) {
        found_internal = true;
        break;
      }
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  return found_internal;
}

void run_external_storage_scan_worker() {
  struct guard_flag { ~guard_flag() { g_usb_scan_running.store(false); } } gf;
  try { winrt::init_apartment(winrt::apartment_type::multi_threaded); } catch (...) {}

  struct raw_vol {
    std::string name;
    std::string path;
    winrt::Windows::Storage::StorageFolder folder{nullptr};
    bool is_removable = false;
    bool is_external_ssd = false;
    bool from_broker = false;
  };
  std::vector<raw_vol> candidates;
  std::string broker_status = "unavailable";

  auto upsert_candidate = [&](const std::string& name, const std::string& path,
                              winrt::Windows::Storage::StorageFolder folder,
                              bool is_rem, bool is_ssd, bool from_brk) {
    const auto key = path.empty() ? std::string() : volume_key(path);
    for (auto& c : candidates) {
      if (!key.empty() && !c.path.empty() && volume_key(c.path) == key) {
        if (!c.folder && folder) c.folder = folder;
        c.is_removable = c.is_removable || is_rem;
        c.is_external_ssd = c.is_external_ssd || is_ssd;
        c.from_broker = c.from_broker || from_brk;
        return;
      }
    }
    candidates.push_back({name, path, folder, is_rem, is_ssd, from_brk});
  };

  // 1. WinRT RemovableDevices broker (authoritative Xbox OS list of external
  //    NTFS / exFAT / FAT32 USB sticks & USB SSDs — NEVER includes internal D:).
  try {
    using winrt::Windows::Storage::KnownFolders;
    auto folders = KnownFolders::RemovableDevices().GetFoldersAsync().get();
    for (const auto& folder : folders) {
      std::string name = host_ws2u8(folder.Name().c_str());
      std::string path;
      try { path = host_ws2u8(folder.Path().c_str()); } catch (...) {}
      upsert_candidate(name, path, folder, true, false, true);
    }
    broker_status = "ready";
  } catch (const winrt::hresult_error& error) {
    char code[16];
    snprintf(code, sizeof(code), "0x%08x", static_cast<unsigned>(error.code().value));
    broker_status = std::string("unavailable ") + code;
  } catch (...) {
    broker_status = "unavailable";
  }

  // 2. Windows.Devices.Portable StorageDevice enumeration (catches external USB
  //    SSDs & enclosures exposed as portable storage devices on Xbox Dev Mode).
  try {
    using winrt::Windows::Devices::Enumeration::DeviceInformation;
    using winrt::Windows::Devices::Portable::StorageDevice;
    auto devs = DeviceInformation::FindAllAsync(StorageDevice::GetDeviceSelector()).get();
    for (const auto& dev : devs) {
      try {
        auto folder = StorageDevice::FromId(dev.Id());
        if (!folder) continue;
        std::string name = host_ws2u8(folder.Name().c_str());
        std::string path;
        try { path = host_ws2u8(folder.Path().c_str()); } catch (...) {}
        upsert_candidate(name, path, folder, true, true, true);
        if (broker_status != "ready") broker_status = "ready";
      } catch (...) {}
    }
  } catch (...) {}

  // 3. Persisted FutureAccessList + in-session user-picked USB/SSD folders.
  try {
    using winrt::Windows::Storage::AccessCache::StorageApplicationPermissions;
    auto fal = StorageApplicationPermissions::FutureAccessList();
    for (const auto& entry : fal.Entries()) {
      try {
        auto item = fal.GetFolderAsync(entry.Token).get();
        if (!item) continue;
        std::string name = host_ws2u8(item.Name().c_str());
        std::string path;
        try { path = host_ws2u8(item.Path().c_str()); } catch (...) {}
        upsert_candidate(name, path, item, true, false, true);
      } catch (...) {}
    }
  } catch (...) {}
  {
    std::lock_guard<std::mutex> lk(g_usb_broker_mu);
    for (const auto& pf : g_user_picked_folders) {
      if (!pf) continue;
      std::string name = host_ws2u8(pf.Name().c_str());
      std::string path;
      try { path = host_ws2u8(pf.Path().c_str()); } catch (...) {}
      upsert_candidate(name, path, pf, true, false, true);
    }
  }

  // 4. Probe logical drive letters D..Z with strict Xbox internal-partition
  //    exclusion (never false-positives internal D:\ DevelopmentFiles or
  //    C:/Q:/S:/T:/U:/X: partitions, while catching external NTFS/exFAT USB
  //    SSDs on E:, F:, G:... even when reported as DRIVE_FIXED).
  wchar_t sys_dir[MAX_PATH] = {};
  GetSystemDirectoryW(sys_dir, MAX_PATH);
  const char os_drive = sys_dir[0] ? (char)std::toupper((unsigned char)sys_dir[0]) : 'C';
  const char local_drive = g_local_state.size() > 1 && g_local_state[1] == ':'
                               ? (char)std::toupper((unsigned char)g_local_state[0]) : 0;
  const char pkg_drive = g_package_dir.size() > 1 && g_package_dir[1] == ':'
                             ? (char)std::toupper((unsigned char)g_package_dir[0]) : 0;

  static std::string s_last_probe_diag;
  std::string probe_diag;
  const DWORD mask = GetLogicalDrives();
  for (char letter = 'D'; letter <= 'Z'; ++letter) {
    if (mask != 0 && !(mask & (1u << (letter - 'A')))) continue;
    const wchar_t wroot[4] = {(wchar_t)letter, L':', L'\\', 0};
    const UINT dtype = GetDriveTypeW(wroot);
    if (dtype != DRIVE_REMOVABLE && dtype != DRIVE_FIXED) continue;
    const std::string root = std::string(1, letter) + ":\\";
    const auto key = volume_key(root);

    bool already_os_usb = false;
    for (auto& c : candidates) {
      if (!c.path.empty() && volume_key(c.path) == key) {
        c.is_removable = c.is_removable || (dtype == DRIVE_REMOVABLE);
        c.is_external_ssd = c.is_external_ssd || (dtype == DRIVE_FIXED);
        already_os_usb = true;
        break;
      }
    }
    if (already_os_usb) continue;

    usb_drive_probe_info pi;
    pi.letter = letter;
    pi.is_removable = (dtype == DRIVE_REMOVABLE);
    pi.is_fixed = (dtype == DRIVE_FIXED);
    pi.from_os_usb_api = false;
    pi.os_drive = os_drive;
    pi.local_drive = local_drive;
    pi.pkg_drive = pkg_drive;

    wchar_t vlabel[128] = {}, fsname[32] = {};
    if (GetVolumeInformationW(wroot, vlabel, 128, nullptr, nullptr, nullptr, fsname, 32)) {
      pi.label = host_ws2u8(vlabel);
      pi.fs = host_ws2u8(fsname);
    }
    ULARGE_INTEGER avail{}, total{}, free_b{};
    if (GetDiskFreeSpaceExW(wroot, &avail, &total, &free_b)) {
      pi.total_bytes = total.QuadPart;
    }
    pi.win32_readable = win32_dir_readable_w(root);
    if (pi.win32_readable && pi.is_fixed) {
      pi.has_internal_os_dirs = win32_dir_has_internal_os_markers(root);
    }

    std::string reason;
    const bool accept = classify_external_usb_volume(pi, &reason);
    probe_diag += std::string(1, letter) + ":(" + (pi.is_removable ? "REM" : "FIX") +
                  "," + (pi.fs.empty() ? "?" : pi.fs) +
                  (pi.label.empty() ? "" : ("," + pi.label)) + "->" + reason + ") ";
    if (!accept) continue;

    // With broadFileSystemAccess declared in AppxManifest.xml, also try opening
    // the external USB/SSD root via WinRT StorageFolder so NTFS drives without
    // ALL APPLICATION PACKAGES ACLs still get full broker browsing + copy!
    winrt::Windows::Storage::StorageFolder bfolder{nullptr};
    try {
      bfolder = winrt::Windows::Storage::StorageFolder::GetFolderFromPathAsync(wroot).get();
    } catch (...) {}

    upsert_candidate(std::string(1, letter) + ":", root, bfolder,
                     pi.is_removable, pi.is_fixed, bfolder != nullptr);
  }
  if (!probe_diag.empty() && probe_diag != s_last_probe_diag) {
    s_last_probe_diag = probe_diag;
    longan::log_line(("storage: probe " + probe_diag).c_str());
  }

  std::set<std::string> internal_names;
  {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((host_u82ws(g_games_dir) + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
      do {
        const std::string fn = host_ws2u8(fd.cFileName);
        if (fn != "." && fn != "..") internal_names.insert(lower_ascii(fn));
      } while (FindNextFileW(h, &fd));
      FindClose(h);
    }
  }

  std::vector<webxfer_storage_volume> out_vols;
  std::map<std::string, winrt::Windows::Storage::StorageFolder> out_folders;
  std::map<std::string, winrt::Windows::Storage::StorageFile> out_files;

  for (const auto& cand : candidates) {
    webxfer_storage_volume vol;
    vol.name = cand.name;
    vol.path = cand.path;
    vol.broker_readable = (cand.folder != nullptr);

    if (!vol.path.empty()) {
      std::wstring wroot = host_u82ws(vol.path);
      if (wroot.size() >= 2 && wroot[1] == L':' && wroot.back() != L'\\') wroot += L'\\';
      wchar_t vlabel[128] = {};
      wchar_t fsname[32] = {};
      if (GetVolumeInformationW(wroot.c_str(), vlabel, 128, nullptr, nullptr, nullptr, fsname, 32)) {
        vol.label = host_ws2u8(vlabel);
        vol.fs = host_ws2u8(fsname);
      }
      ULARGE_INTEGER avail{}, total{}, free_b{};
      if (GetDiskFreeSpaceExW(wroot.c_str(), &avail, &total, &free_b)) {
        vol.total_bytes = total.QuadPart;
        vol.free_bytes = avail.QuadPart;
      }
      if (!vol.label.empty() && vol.name.find(vol.label) == std::string::npos) {
        if (vol.path.size() >= 2 && vol.path[1] == ':')
          vol.name = vol.path.substr(0, 2) + " " + vol.label;
        else
          vol.name = vol.label;
      } else if (vol.name.empty() && vol.path.size() >= 2) {
        vol.name = vol.path.substr(0, 2);
      }
    }

    vol.win32_readable = win32_dir_readable_w(vol.path);
    std::map<std::string, size_t> seen_items;

    auto add_item = [&](const std::string& disp_name, const std::string& full_path,
                        const std::string& kind, const std::string& exe_rel,
                        uint64_t sz, bool w32_ok,
                        winrt::Windows::Storage::StorageFolder bfolder,
                        winrt::Windows::Storage::StorageFile bfile) {
      const std::string ik = kind + "|" + volume_key(full_path);
      const auto [it, inserted] = seen_items.emplace(ik, vol.items.size());
      if (!inserted) {
        const auto& existing = vol.items[it->second];
        if (bfolder) out_folders.emplace(existing.id, std::move(bfolder));
        if (bfile) out_files.emplace(existing.id, std::move(bfile));
        return;
      }
      // Stable across polls and independent of volume or directory iteration order.
      uint64_t hash = 14695981039346656037ull;
      for (unsigned char c : volume_key(vol.path.empty() ? vol.name : vol.path) + "|" + ik) {
        hash ^= c;
        hash *= 1099511628211ull;
      }
      webxfer_usb_item item;
      item.id = "usb-" + std::to_string(hash);
      item.name = disp_name;
      item.volume_path = vol.path.empty() ? vol.name : vol.path;
      item.fs = vol.fs;
      item.path = full_path;
      item.kind = kind;
      item.exe = exe_rel;
      item.size_bytes = sz;
      item.win32_readable = w32_ok;
      item.installed_internal = (internal_names.count(lower_ascii(disp_name)) > 0);
      if (bfolder) out_folders.emplace(item.id, std::move(bfolder));
      if (bfile) out_files.emplace(item.id, std::move(bfile));
      vol.items.push_back(std::move(item));
    };

    if (!vol.path.empty()) {
      std::string base = vol.path;
      if (base.back() != '\\' && base.back() != '/') base += '\\';

      if (cand.from_broker && base.size() > 3) {
        std::string first_exe;
        if (win32_dir_has_game_w(vol.path, 0, &first_exe)) {
          add_item(sanitize_usb_item_name(cand.name, "folder"), vol.path, "folder",
                   first_exe, 0, true, cand.folder, nullptr);
        }
      }

      std::vector<std::string> candidate_containers;
      for (const char* sub : k_game_containers) candidate_containers.push_back(base + sub);
      candidate_containers.push_back(base + "SteamLibrary\\steamapps\\common");

      for (const auto& cpath : candidate_containers) {
        if (!win32_dir_readable_w(cpath)) continue;
        vol.win32_readable = true;
        vol.game_roots.push_back(cpath);
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((host_u82ws(cpath) + L"\\*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
          do {
            const std::string fn = host_ws2u8(fd.cFileName);
            if (fn == "." || fn == ".." || fn == "__MACOSX") continue;
            const std::string ep = cpath + "\\" + fn;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
              std::string first_exe;
              if (win32_dir_has_game_w(ep, 0, &first_exe)) {
                add_item(sanitize_usb_item_name(fn, "folder"), ep, "folder",
                         first_exe, 0, true, nullptr, nullptr);
              }
            } else {
              std::string kind;
              if (is_game_archive_ext(lower_ascii(fn), &kind) && win32_file_readable_w(ep)) {
                const uint64_t sz = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
                add_item(sanitize_usb_item_name(fn, kind), ep, kind, "", sz, true,
                         nullptr, nullptr);
              }
            }
          } while (FindNextFileW(h, &fd));
          FindClose(h);
        }
      }

      WIN32_FIND_DATAW rfd{};
      HANDLE rh = FindFirstFileW((host_u82ws(base) + L"*").c_str(), &rfd);
      if (rh != INVALID_HANDLE_VALUE) {
        do {
          const std::string fn = host_ws2u8(rfd.cFileName);
          const std::string full = base + fn;
          if (rfd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (is_reserved_usb_root_dir(fn)) continue;
            std::string first_exe;
            if (win32_dir_has_game_w(full, 0, &first_exe)) {
              add_item(sanitize_usb_item_name(fn, "folder"), full, "folder",
                       first_exe, 0, true, nullptr, nullptr);
            }
          } else {
            std::string kind;
            if (is_game_archive_ext(lower_ascii(fn), &kind) && win32_file_readable_w(full)) {
              const uint64_t sz = ((uint64_t)rfd.nFileSizeHigh << 32) | rfd.nFileSizeLow;
              add_item(sanitize_usb_item_name(fn, kind), full, kind, "", sz, true,
                       nullptr, nullptr);
            }
          }
        } while (FindNextFileW(rh, &rfd));
        FindClose(rh);
      }
    }

    // A readable volume can still expose some files only through the broker.
    if (cand.folder) {
      auto inspect_broker_game = [&](const winrt::Windows::Storage::StorageFolder& gf) {
        const std::string gname = host_ws2u8(gf.Name().c_str());
        if (is_reserved_usb_root_dir(gname)) return;
        try {
          std::string exe;
          auto files = gf.GetFilesAsync().get();
          for (const auto& f : files) {
            const std::string fn = host_ws2u8(f.Name().c_str());
            const std::string low = lower_ascii(fn);
            if (low.size() > 4 && low.compare(low.size() - 4, 4, ".exe") == 0 && !is_junk_exe(fn)) {
              exe = fn;
              break;
            }
          }
          if (exe.empty()) {
            auto subs = gf.GetFoldersAsync().get();
            for (const auto& sf : subs) {
              auto sfiles = sf.GetFilesAsync().get();
              for (const auto& f : sfiles) {
                const std::string fn = host_ws2u8(f.Name().c_str());
                const std::string low = lower_ascii(fn);
                if (low.size() > 4 && low.compare(low.size() - 4, 4, ".exe") == 0 && !is_junk_exe(fn)) {
                  exe = host_ws2u8(sf.Name().c_str()) + "\\" + fn;
                  break;
                }
              }
              if (!exe.empty()) break;
            }
          }
          if (!exe.empty()) {
            std::string fpath;
            try { fpath = host_ws2u8(gf.Path().c_str()); } catch (...) {}
            const bool r32 = win32_dir_has_game_w(fpath, 0, nullptr);
            add_item(sanitize_usb_item_name(gname, "folder"),
                     fpath.empty() ? (vol.name + "\\" + gname) : fpath,
                     "folder", exe, 0, r32, gf, nullptr);
          }
        } catch (...) {}
      };

      try {
        auto root_files = cand.folder.GetFilesAsync().get();
        for (const auto& f : root_files) {
          const std::string fn = host_ws2u8(f.Name().c_str());
          std::string kind;
          if (!is_game_archive_ext(lower_ascii(fn), &kind)) continue;
          std::string fpath;
          try { fpath = host_ws2u8(f.Path().c_str()); } catch (...) {}
          add_item(sanitize_usb_item_name(fn, kind),
                   fpath.empty() ? (vol.name + "\\" + fn) : fpath,
                   kind, "", 0, win32_file_readable_w(fpath), nullptr, f);
        }
        auto root_folders = cand.folder.GetFoldersAsync().get();
        for (const auto& rf : root_folders) {
          const std::string rname = host_ws2u8(rf.Name().c_str());
          const std::string low = lower_ascii(rname);
          if (is_game_container(low)) {
            auto sub_files = rf.GetFilesAsync().get();
            for (const auto& sf : sub_files) {
              const std::string sfn = host_ws2u8(sf.Name().c_str());
              std::string kind;
              if (!is_game_archive_ext(lower_ascii(sfn), &kind)) continue;
              std::string spath;
              try { spath = host_ws2u8(sf.Path().c_str()); } catch (...) {}
              add_item(sanitize_usb_item_name(sfn, kind),
                       spath.empty() ? (vol.name + "\\" + rname + "\\" + sfn) : spath,
                       kind, "", 0, win32_file_readable_w(spath), nullptr, sf);
            }
            auto sub_folders = rf.GetFoldersAsync().get();
            for (const auto& gf : sub_folders) inspect_broker_game(gf);
          } else {
            inspect_broker_game(rf);
          }
        }
      } catch (...) {}
    }

    if (cand.is_removable || cand.is_external_ssd || cand.from_broker ||
        !vol.game_roots.empty() || !vol.items.empty()) {
      std::sort(vol.items.begin(), vol.items.end(), [](const auto& a, const auto& b) {
        return a.id < b.id;
      });
      if (vol.fs.empty() && cand.from_broker) vol.fs = cand.is_external_ssd ? "USB SSD" : "USB";
      out_vols.push_back(std::move(vol));
    }
  }

  std::sort(out_vols.begin(), out_vols.end(), [](const auto& a, const auto& b) {
    if (a.path != b.path) return a.path < b.path;
    return a.name < b.name;
  });

  {
    std::lock_guard<std::mutex> lk(g_usb_scan_mu);
    g_usb_scan_vols = std::move(out_vols);
    g_usb_scan_folders = std::move(out_folders);
    g_usb_scan_files = std::move(out_files);
    g_usb_scan_broker_status = broker_status;
  }
  g_usb_scan_ready.store(true);
}

bool win32_copy_file_progress(const std::string& src, const std::string& dst,
                              uint64_t total_bytes, uint64_t* done_bytes,
                              const std::string& phase_label, const std::string& item_label,
                              std::string* err) {
  FILE* in = _wfopen(host_u82ws(src).c_str(), L"rb");
  if (!in) {
    if (err) *err = "Read error on USB file: " + item_label;
    return false;
  }
  FILE* out = _wfopen(host_u82ws(dst).c_str(), L"wb");
  if (!out) {
    fclose(in);
    if (err) *err = "Write error on Xbox storage: " + item_label;
    return false;
  }
  std::vector<char> buf(4 * 1024 * 1024);
  std::vector<char> out_io(1024 * 1024);
  setvbuf(out, out_io.data(), _IOFBF, out_io.size());
  bool ok = true;
  while (true) {
    const size_t rd = fread(buf.data(), 1, buf.size(), in);
    if (rd == 0) {
      if (ferror(in)) {
        ok = false;
        if (err) *err = "Read error on USB file: " + item_label;
      }
      break;
    }
    if (fwrite(buf.data(), 1, rd, out) != rd) {
      ok = false;
      if (err) *err = "Disk full or write error writing " + item_label;
      break;
    }
    *done_bytes += rd;
    g_usb_copy_done.store(*done_bytes);
    webxfer_set_usb_install_status(true, phase_label, *done_bytes, total_bytes, "");
  }
  if (fclose(out) != 0 && ok) {
    ok = false;
    if (err) *err = "Disk full flushing " + item_label;
  }
  fclose(in);
  return ok;
}

bool win32_copy_tree_progress(const std::string& src, const std::string& dst,
                              uint64_t total_bytes, uint64_t* done_bytes,
                              const std::string& label, std::string* err) {
  CreateDirectoryW(host_u82ws(dst).c_str(), nullptr);
  WIN32_FIND_DATAW fd{};
  HANDLE h = FindFirstFileW((host_u82ws(src) + L"\\*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) {
    if (err) *err = "Cannot read source USB directory";
    return false;
  }
  bool ok = true;
  do {
    const std::string fn = host_ws2u8(fd.cFileName);
    if (fn == "." || fn == ".." || fn == "__MACOSX") continue;
    const std::string s_path = src + "\\" + fn;
    const std::string d_path = dst + "\\" + fn;
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      if (!win32_copy_tree_progress(s_path, d_path, total_bytes, done_bytes, label, err)) {
        ok = false;
        break;
      }
    } else if (!win32_copy_file_progress(s_path, d_path, total_bytes, done_bytes,
                                         "Copying " + label, fn, err)) {
      ok = false;
      break;
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  return ok;
}

bool broker_copy_file_stream(const winrt::Windows::Storage::StorageFile& file,
                             const std::string& dst_path, uint64_t total_bytes,
                             uint64_t* done_bytes, const std::string& label,
                             std::string* err) {
  try {
    using namespace winrt::Windows::Storage::Streams;
    auto stream = file.OpenReadAsync().get();
    Buffer rbuf(1024 * 1024);
    std::vector<uint8_t> bytes(1024 * 1024);
    FILE* out = _wfopen(host_u82ws(dst_path).c_str(), L"wb");
    if (!out) {
      if (err) *err = "Cannot create Xbox destination file";
      return false;
    }
    std::vector<char> out_io(1024 * 1024);
    setvbuf(out, out_io.data(), _IOFBF, out_io.size());
    bool ok = true;
    while (true) {
      auto chunk = stream.ReadAsync(rbuf, rbuf.Capacity(), InputStreamOptions::Partial).get();
      const size_t n = chunk.Length();
      if (!n) break;
      auto reader = DataReader::FromBuffer(chunk);
      reader.ReadBytes(winrt::array_view<uint8_t>(bytes.data(), bytes.data() + n));
      if (fwrite(bytes.data(), 1, n, out) != n) {
        ok = false;
        if (err) *err = "Insufficient Xbox storage during copy";
        break;
      }
      *done_bytes += n;
      g_usb_copy_done.store(*done_bytes);
      webxfer_set_usb_install_status(true, "Downloading " + label,
                                     *done_bytes, total_bytes, "");
    }
    if (fclose(out) != 0 && ok) {
      ok = false;
      if (err) *err = "Insufficient Xbox storage finishing copy";
    }
    return ok;
  } catch (...) {
    if (err) *err = "WinRT broker read failed for " + label;
    return false;
  }
}

bool broker_copy_folder_tree(const winrt::Windows::Storage::StorageFolder& folder,
                             const std::string& dst_dir, uint64_t total_bytes,
                             uint64_t* done_bytes, const std::string& label,
                             std::string* err) {
  try {
    CreateDirectoryW(host_u82ws(dst_dir).c_str(), nullptr);
    for (const auto& f : folder.GetFilesAsync().get()) {
      const std::string fn = host_ws2u8(f.Name().c_str());
      if (!broker_copy_file_stream(f, dst_dir + "\\" + fn, total_bytes, done_bytes, label, err))
        return false;
    }
    for (const auto& sub : folder.GetFoldersAsync().get()) {
      const std::string sn = host_ws2u8(sub.Name().c_str());
      if (sn == "__MACOSX") continue;
      if (!broker_copy_folder_tree(sub, dst_dir + "\\" + sn, total_bytes, done_bytes, label, err))
        return false;
    }
    return true;
  } catch (...) {
    if (err) *err = "WinRT broker folder traversal failed";
    return false;
  }
}

void usb_install_worker(webxfer_usb_item item, std::string target_name,
                        winrt::Windows::Storage::StorageFolder bfolder,
                        winrt::Windows::Storage::StorageFile bfile) {
  try { winrt::init_apartment(winrt::apartment_type::multi_threaded); } catch (...) {}
  const std::string dst_base = g_games_dir + "\\" + target_name;
  // Dev Mode D: drive (issue #21): stage on the same volume as the resolved
  // games root. Copying/extracting a large USB game into LocalState\incoming
  // would fill U: before the final move to D: could happen.
  const std::string stage_root = under_dev_drive(g_games_dir)
      ? dev_drive_incoming_dir()
      : g_local_state + "\\incoming";
  const std::string stage =
      stage_root + "\\usb-" + std::to_string(GetTickCount64());
  CreateDirectoryW(host_u82ws(stage_root).c_str(), nullptr);
  CreateDirectoryW(host_u82ws(stage).c_str(), nullptr);
  std::string err;
  uint64_t done = 0;
  uint64_t total = item.size_bytes;
  if (total == 0 && item.kind == "folder" && item.win32_readable && !item.path.empty()) {
    total = calc_dir_size_w(item.path);
  }
  g_usb_copy_total.store(total);
  g_usb_copy_done.store(0);
  {
    std::lock_guard<std::mutex> lk(g_usb_copy_mu);
    g_usb_copy_label = target_name;
  }
  webxfer_set_usb_install_status(true, "Downloading " + target_name + " from USB", 0, total, "");

  bool ok = false;
  if (item.kind == "folder") {
    const std::string stage_game = stage + "\\" + target_name;
    if (item.win32_readable && !item.path.empty()) {
      ok = win32_copy_tree_progress(item.path, stage_game, total, &done, target_name, &err);
    }
    if (!ok && bfolder) {
      done = 0;
      ok = broker_copy_folder_tree(bfolder, stage_game, total, &done, target_name, &err);
    }
    if (ok) {
      if (GetFileAttributesW(host_u82ws(dst_base).c_str()) != INVALID_FILE_ATTRIBUTES) {
        host_delete_dir_recursive(dst_base);
      }
      if (!MoveFileExW(host_u82ws(stage_game).c_str(), host_u82ws(dst_base).c_str(),
                       MOVEFILE_COPY_ALLOWED | MOVEFILE_REPLACE_EXISTING)) {
        ok = false;
        err = "Cannot finalize install folder in the games root";
      }
    }
  } else if (item.kind == "zip") {
    const std::string local_zip = stage + "\\payload.zip";
    std::string zip_src = item.path;
    if (!item.win32_readable && bfile) {
      ok = broker_copy_file_stream(bfile, local_zip, total, &done, target_name, &err);
      zip_src = local_zip;
    } else if (!item.path.empty()) {
      ok = true;
    }
    if (ok) {
      const std::string stage_game = stage + "\\" + target_name;
      CreateDirectoryW(host_u82ws(stage_game).c_str(), nullptr);
      webxfer_set_usb_install_status(true, "Extracting " + target_name, done, total, "");
      std::string znote;
      if (!webxfer_extract_zip_to_dir(zip_src, stage_game, &znote, true)) {
        ok = false;
        err = "ZIP extract failed: " + znote;
      } else {
        if (GetFileAttributesW(host_u82ws(dst_base).c_str()) != INVALID_FILE_ATTRIBUTES) {
          host_delete_dir_recursive(dst_base);
        }
        if (!MoveFileExW(host_u82ws(stage_game).c_str(), host_u82ws(dst_base).c_str(),
                         MOVEFILE_COPY_ALLOWED | MOVEFILE_REPLACE_EXISTING)) {
          ok = false;
          err = "Cannot move extracted game to Xbox Library";
        }
      }
    }
  } else if (item.kind == "iso") {
    std::string ext = ".iso";
    const size_t dot = item.path.rfind('.');
    if (dot != std::string::npos) ext = lower_ascii(item.path.substr(dot));
    const std::string stage_iso = stage + "\\" + target_name + ext;
    const std::string dst_iso = g_games_dir + "\\" + target_name + ext;
    if (bfile && !item.win32_readable) {
      ok = broker_copy_file_stream(bfile, stage_iso, total, &done, target_name, &err);
    } else if (!item.path.empty()) {
      ok = win32_copy_file_progress(item.path, stage_iso, total, &done,
                                    "Copying " + target_name, target_name + ext, &err);
    }
    if (ok) {
      if (!MoveFileExW(host_u82ws(stage_iso).c_str(), host_u82ws(dst_iso).c_str(),
                       MOVEFILE_COPY_ALLOWED | MOVEFILE_REPLACE_EXISTING)) {
        ok = false;
        err = "Cannot save disc image to Xbox Library";
      }
    }
  }

  host_delete_dir_recursive(stage);
  {
    std::lock_guard<std::mutex> lk(g_usb_copy_mu);
    g_usb_copy_toast = ok ? ("Installed from USB: " + target_name)
                          : ("USB install failed: " + (err.empty() ? "unknown error" : err));
  }
  webxfer_set_usb_install_status(false, "", done, total, err,
                                 ok ? ("USB -> " + target_name) : "");
  g_usb_copy_active.store(false);
  g_usb_copy_needs_rescan.store(true);
}

}  // namespace

void init(const std::string& local_state, const std::string& games_dir,
          const std::string& package_dir) {
  g_local_state = local_state;
  g_games_dir = games_dir;
  g_package_dir = package_dir;
  g_committed_shelf_sig.clear();
  g_pending_shelf_sig.clear();
  g_has_pending_shelf_sig = false;
  g_pending_shelf_polls = 0;
  g_pending_shelf_first_ms = 0;
}

bool poll(bool force) {
  static ULONGLONG next_probe = 0;
  const ULONGLONG now = GetTickCount64();
  bool notify_changed = false;

  if (g_usb_scan_ready.exchange(false)) {
    std::vector<webxfer_storage_volume> vols;
    std::string broker_status;
    std::map<std::string, winrt::Windows::Storage::StorageFolder> folders;
    std::map<std::string, winrt::Windows::Storage::StorageFile> files;
    {
      std::lock_guard<std::mutex> lk(g_usb_scan_mu);
      vols = std::move(g_usb_scan_vols);
      broker_status = g_usb_scan_broker_status;
      folders = std::move(g_usb_scan_folders);
      files = std::move(g_usb_scan_files);
    }

    std::vector<shelf_vol_sig> sig = make_shelf_sig(vols);
    if (sig == g_committed_shelf_sig) {
      g_has_pending_shelf_sig = false;
      g_pending_shelf_polls = 0;
      g_pending_shelf_first_ms = 0;
      const bool first_broker_settle =
          (g_usb_broker_status == "checking" && broker_status != "checking");
      {
        std::lock_guard<std::mutex> blk(g_usb_broker_mu);
        g_usb_broker_folders = std::move(folders);
        g_usb_broker_files = std::move(files);
      }
      g_external_volumes = std::move(vols);
      ++g_volume_revision;
      g_usb_broker_status = broker_status;
      webxfer_set_external_storage(g_external_volumes, broker_status);
      if (first_broker_settle) {
        log_line(("storage: USB/external discovery (" + broker_status +
                  "), volumes=" + std::to_string(g_external_volumes.size())).c_str());
      }
    } else if (!g_has_pending_shelf_sig || sig != g_pending_shelf_sig) {
      // First observation of a new USB state (or reading changed while pending):
      // require stability across at least 2 polls and ~1 s before firing.
      g_has_pending_shelf_sig = true;
      g_pending_shelf_sig = std::move(sig);
      g_pending_shelf_polls = 1;
      g_pending_shelf_first_ms = now;
      if (next_probe > now + 1050ull) next_probe = now + 1050ull;
    } else {
      ++g_pending_shelf_polls;
      if (g_pending_shelf_polls >= 2 && (now - g_pending_shelf_first_ms) >= 1000ull) {
        g_has_pending_shelf_sig = false;
        g_pending_shelf_polls = 0;
        g_pending_shelf_first_ms = 0;
        g_committed_shelf_sig = std::move(g_pending_shelf_sig);
        const size_t prev_cnt = g_external_volumes.size();
        {
          std::lock_guard<std::mutex> blk(g_usb_broker_mu);
          g_usb_broker_folders = std::move(folders);
          g_usb_broker_files = std::move(files);
        }
        g_external_volumes = std::move(vols);
        ++g_volume_revision;
        g_usb_broker_status = broker_status;
        webxfer_set_external_storage(g_external_volumes, broker_status);
        log_line(("storage: USB/external discovery (" + broker_status +
                  "), volumes=" + std::to_string(g_external_volumes.size())).c_str());
        if (g_external_volumes.size() > prev_cnt && !g_external_volumes.empty()) {
          const auto& v = g_external_volumes.back();
          ui_toast(host_u82ws("USB Drive detected: " + v.name +
                              (v.fs.empty() ? "" : " [" + v.fs + "]")), 3.2f);
        }
        notify_changed = true;
      } else {
        const ULONGLONG confirm_at = g_pending_shelf_first_ms + 1050ull;
        if (next_probe > confirm_at) next_probe = confirm_at;
      }
    }
  }

  if ((force || now >= next_probe) && !g_usb_scan_running.exchange(true)) {
    next_probe = now + (g_has_pending_shelf_sig ? 1050ull : 3000ull);
    try {
      std::thread(run_external_storage_scan_worker).detach();
    } catch (...) {
      g_usb_scan_running.store(false);
    }
  }
  return notify_changed;
}

void begin_folder_picker() {
  if (g_folder_picker_op) return;
  try {
    using namespace winrt::Windows::Storage::Pickers;
    FolderPicker picker;
    picker.SuggestedStartLocation(PickerLocationId::ComputerFolder);
    picker.FileTypeFilter().Append(L"*");
    g_folder_picker_op = picker.PickSingleFolderAsync();
  } catch (...) {
    g_folder_picker_op = nullptr;
    ui_toast(L"Xbox Folder Picker unavailable on this view", 2.8f);
  }
}

void poll_folder_picker() {
  using winrt::Windows::Foundation::AsyncStatus;
  if (!g_folder_picker_op || g_folder_picker_op.Status() == AsyncStatus::Started) return;
  try {
    if (g_folder_picker_op.Status() == AsyncStatus::Completed) {
      auto folder = g_folder_picker_op.GetResults();
      if (folder) {
        std::string pname = host_ws2u8(folder.Name().c_str());
        std::string ppath;
        try { ppath = host_ws2u8(folder.Path().c_str()); } catch (...) {}
        {
          std::lock_guard<std::mutex> lk(g_usb_broker_mu);
          g_user_picked_folders.push_back(folder);
        }
        try {
          using winrt::Windows::Storage::AccessCache::StorageApplicationPermissions;
          StorageApplicationPermissions::FutureAccessList().Add(folder);
        } catch (...) {}
        log_line(("storage: user picked USB folder: " + pname +
                  (ppath.empty() ? "" : (" (" + ppath + ")"))).c_str());
        ui_toast(host_u82ws("Attached USB folder: " + pname), 3.0f);
        poll(true);
      }
    }
  } catch (...) {}
  g_folder_picker_op = nullptr;
}

bool start_install_by_id(const std::string& item_id, const std::string& custom_name) {
  if (g_usb_copy_active.exchange(true)) {
    ui_toast(L"A USB download is already in progress", 2.5f);
    return false;
  }
  webxfer_usb_item found{};
  bool has = false;
  for (const auto& vol : g_external_volumes) {
    for (const auto& it : vol.items) {
      if (it.id == item_id) {
        found = it;
        has = true;
        break;
      }
    }
    if (has) break;
  }
  if (!has) {
    g_usb_copy_active.store(false);
    ui_toast(L"USB item no longer available — rescanning", 2.5f);
    return false;
  }
  std::string target = custom_name.empty() ? found.name : custom_name;
  if (!webxfer_sanitize_game_name(target, &target)) target = found.name;

  winrt::Windows::Storage::StorageFolder bfolder{nullptr};
  winrt::Windows::Storage::StorageFile bfile{nullptr};
  {
    std::lock_guard<std::mutex> lk(g_usb_broker_mu);
    auto itf = g_usb_broker_folders.find(item_id);
    if (itf != g_usb_broker_folders.end()) bfolder = itf->second;
    auto itfi = g_usb_broker_files.find(item_id);
    if (itfi != g_usb_broker_files.end()) bfile = itfi->second;
  }

  ui_toast(host_u82ws("Downloading " + target + " from USB to Xbox SSD…"), 3.0f);
  try {
    std::thread(usb_install_worker, found, target, bfolder, bfile).detach();
    return true;
  } catch (...) {
    g_usb_copy_active.store(false);
    ui_toast(L"Failed to start USB installer thread", 2.5f);
    return false;
  }
}

bool poll_install_finished(std::string* out_toast) {
  if (!g_usb_copy_needs_rescan.exchange(false)) return false;
  if (out_toast) {
    std::lock_guard<std::mutex> lk(g_usb_copy_mu);
    out_toast->swap(g_usb_copy_toast);
  }
  return true;
}

void get_copy_progress(bool* out_active, uint64_t* out_done,
                       uint64_t* out_total, std::string* out_label) {
  if (out_active) *out_active = g_usb_copy_active.load();
  if (out_done) *out_done = g_usb_copy_done.load();
  if (out_total) *out_total = g_usb_copy_total.load();
  if (out_label) {
    std::lock_guard<std::mutex> lk(g_usb_copy_mu);
    *out_label = g_usb_copy_label;
  }
}

const std::vector<webxfer_storage_volume>& volumes() { return g_external_volumes; }
uint64_t volume_revision() { return g_volume_revision; }

bool find_item_at_index(int index, std::string* out_id, std::string* out_name) {
  int i = 0;
  for (const auto& vol : g_external_volumes) {
    for (const auto& it : vol.items) {
      if (i++ == index) {
        if (out_id) *out_id = it.id;
        if (out_name) *out_name = it.name;
        return true;
      }
    }
  }
  return false;
}

}  // namespace usb_storage
}  // namespace longan
