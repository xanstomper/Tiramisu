// tiramisu/src/trt/engine_synthesizer.cpp
// Autonomous Engine Synthesizer & Adaptive Execution Harness.
//
// Detection order, highest evidence first:
//   1. The chosen exe's PE headers   (PE32 vs PE64, CLR/managed bit)
//   2. Its real import + delay-import module table (read on demand and bounds-checked)
//   3. Runtime-loaded engine DLLs sitting next to it (Unity/Godot/FNA)
//   4. Data markers on disk (data.win, .pck, .pak, .vpk)
// Nothing is classified from a bare filename guess like "options.ini".
#include "engine_synthesizer.h"
#include "needs_live.h"
#include "pe.h"
#include "trt.h"
#include "thunk.h"
#include "dynamic_api.h"
#include "apiset.h"
#include "images.h"
#include "bridge_d3d.h"
#include "bridge_d3d12.h"
#include "bridge_d3d9.h"
#include "bridge_d3dx9.h"
#include "bridge_d3d8.h"
#include "bridge_ddraw.h"
#include "bridge_vulkan.h"
#include "bridge_opengl32.h"
#include "bridge_audio.h"
#include "bridge_dsound.h"
#include "bridge_openal.h"
#include "bridge_wasapi.h"
#include "bridge_fmod.h"
#include "bridge_wwise.h"
#include "bridge_bink.h"
#include "bridge_criware.h"
#include "bridge_miles.h"
#include "bridge_oodle.h"
#include "bridge_dstorage.h"
#include "bridge_eos.h"
#include "bridge_vivox_playfab.h"
#include "bridge_gameinput.h"
#include "bridge_xinput.h"
#include "bridge_hid.h"
#include "bridge_winrt.h"
#include "bridge_steam.h"
#include "bridge_nvapi.h"
#include "bridge_d3dx.h"
#include "bridge_gdiplus.h"
#include "bridge_mmedia.h"
#include "bridge_avifil32.h"
#include "bridge_mf.h"
#include "bridge_directshow.h"
#include "bridge_dinput.h"
#include "bridge_comctl.h"
#include "bridge_msi.h"
#include "bridge_ktmw32.h"
#include "bridge_wldap32.h"
#include "bridge_directplay.h"
#include "bridge_sys_extras.h"
#include "bridge_psapi.h"
#include "bridge_ws2.h"
#include "bridge_ole.h"
#include "bridge_shell.h"
#include "bridge_shlwapi.h"
#include "bridge_actctx.h"
#include "bridge_version.h"
#include "bridge_imm32.h"
#include "bridge_urlmon.h"
#include "bridge_dmusic.h"
#include "bridge_net_services.h"
#include "bridge_mfc.h"
#include "bridge_wininet.h"
#include "bridge_winhttp.h"
#include "bridge_iphlpapi.h"
#include "bridge_crypt32.h"
#include "bridge_dbghelp.h"
#include "bridge_winmm.h"
#include "bridge_gdi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <algorithm>
#include <cctype>
#include <deque>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>

#ifdef _WIN32
#include <windows.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

char lower_char(char c) {
  return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

std::string lower_str(std::string s) {
  for (char& c : s) c = lower_char(c);
  return s;
}

std::string path_join(const std::string& a, const std::string& b) {
  if (a.empty()) return b;
  if (b.empty()) return a;
  char sep = '/';
#ifdef _WIN32
  sep = '\\';
#endif
  if (a.back() == '/' || a.back() == '\\') return a + b;
  return a + sep + b;
}

std::string normalize_exe_hint(std::string path) {
  if (path.find_first_of(":\r\n") != std::string::npos ||
      path.find('\0') != std::string::npos) return {};
  std::replace(path.begin(), path.end(), '\\', '/');
  if (path.empty() || path.front() == '/') return {};
  std::string normalized;
  for (size_t start = 0; start < path.size();) {
    const size_t end = path.find('/', start);
    const std::string part = path.substr(start, end - start);
    if (part == "..") return {};
    if (part != "." && !part.empty()) {
      if (part.back() == '.' || part.back() == ' ') return {};
      normalized = path_join(normalized, part);
    }
    if (end == std::string::npos) break;
    start = end + 1;
  }
  return normalized;
}

bool file_exists(const std::string& p) {
#ifdef _WIN32
  DWORD a = GetFileAttributesA(p.c_str());
  return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
#else
  struct stat st;
  return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
#endif
}

bool dir_exists(const std::string& p) {
#ifdef _WIN32
  DWORD a = GetFileAttributesA(p.c_str());
  return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
#else
  struct stat st;
  return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

bool make_directory(const std::string& p) {
  if (p.empty() || dir_exists(p)) return true;
#ifdef _WIN32
  return CreateDirectoryA(p.c_str(), NULL) != 0 || GetLastError() == ERROR_ALREADY_EXISTS;
#else
  return mkdir(p.c_str(), 0755) == 0 || errno == EEXIST;
#endif
}

std::string json_escape(const std::string& in) {
  std::string out;
  out.reserve(in.size() + 8);
  for (unsigned char c : in) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out += (char)c;
        }
    }
  }
  return out;
}

// Child directory names (not paths) of one host directory. Used by the engine
// payload closure check, which needs directories (Cuphead_Data, Content) rather
// than the file list the classifier walks.
std::vector<std::string> list_child_dirs(const std::string& dir) {
  std::vector<std::string> out;
#if defined(_WIN32)
  WIN32_FIND_DATAA fd;
  HANDLE h = FindFirstFileA((dir + "\\*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return out;
  do {
    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
    if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
    out.push_back(fd.cFileName);
  } while (FindNextFileA(h, &fd));
  FindClose(h);
#else
  DIR* d = opendir(dir.c_str());
  if (!d) return out;
  struct dirent* de;
  while ((de = readdir(d)) != nullptr) {
    if (de->d_name[0] == '.' && (de->d_name[1] == 0 ||
                                 (de->d_name[1] == '.' && de->d_name[2] == 0)))
      continue;
    std::string p = path_join(dir, de->d_name);
    if (dir_exists(p)) out.push_back(de->d_name);
  }
  closedir(d);
#endif
  return out;
}

bool ends_with_ci(const std::string& s, const std::string& suffix) {
  if (s.size() < suffix.size()) return false;
  return lower_str(s.substr(s.size() - suffix.size())) == lower_str(suffix);
}

// ---------------------------------------------------------------------------
// Verdict detection lists (audit 2026-12-22 #1/#12). Detection only: kernel
// anti-cheat and copy protection are NOT SUPPORTED plainly; nothing here
// emulates, stubs around, or bypasses either. The runtime list matches the
// tools' lists (tools/auto-compat.py, tools/titlebuild.py) widened with the
// helper/driver file names titles actually ship in the folder, because the
// main exe frequently never imports the anti-cheat directly.
// ---------------------------------------------------------------------------
bool contains_any(const std::string& lower, const char* const* needles,
                  size_t count) {
  for (size_t i = 0; i < count; ++i)
    if (lower.find(needles[i]) != std::string::npos) return true;
  return false;
}

std::string base_name_lower(const std::string& path) {
  const size_t slash = path.find_last_of("/\\");
  return lower_str(slash == std::string::npos ? path : path.substr(slash + 1));
}

std::string stem_of(const std::string& base_lower) {
  const size_t dot = base_lower.find_last_of('.');
  return dot == std::string::npos ? base_lower : base_lower.substr(0, dot);
}

std::string parent_directory(const std::string& path);

// ---------------------------------------------------------------------------
// Unreal Engine specifics shared by classification, payload closure, the
// launch command line, the written profile and the settings writer. One
// definition of "where a UE payload lives" and "which keys the synthesized
// GameUserSettings.ini carries" keeps every caller consistent.
// ---------------------------------------------------------------------------

bool is_unreal_shipping_stem(const std::string& stem_lower) {
  return ends_with_ci(stem_lower, "-win64-shipping") ||
         ends_with_ci(stem_lower, "-win32-shipping") ||
         ends_with_ci(stem_lower, "-shipping");
}

// Unreal titles ship a bootstrapper beside the real shipping binary
// (GameLauncher.exe, Launcher.exe, ...). It never owns the engine payload.
bool is_unreal_launcher_stem(const std::string& stem_lower) {
  return stem_lower == "launcher" || ends_with_ci(stem_lower, "launcher") ||
         stem_lower.find("unreallancher") != std::string::npos;
}

std::string normalized_rel(const std::string& rel) {
  std::string out = lower_str(rel);
  std::replace(out.begin(), out.end(), '\\', '/');
  return out;
}

std::vector<std::string> path_components_lower(const std::string& rel) {
  std::vector<std::string> parts;
  std::string cur;
  for (size_t i = 0; i <= rel.size(); ++i) {
    const char c = i < rel.size() ? rel[i] : '/';
    if (c == '/' || c == '\\') {
      if (!cur.empty()) {
        parts.push_back(lower_str(cur));
        cur.clear();
      }
    } else {
      cur += c;
    }
  }
  return parts;
}

bool has_adjacent_component(const std::vector<std::string>& parts,
                            const std::string& a, const std::string& b) {
  for (size_t i = 0; i + 1 < parts.size(); ++i) {
    if (parts[i] == a && parts[i + 1] == b) return true;
  }
  return false;
}

bool is_unreal_archive_name(const std::string& name) {
  return ends_with_ci(name, ".pak") || ends_with_ci(name, ".utoc") ||
         ends_with_ci(name, ".ucas");
}

struct unreal_payload_scan {
  std::vector<std::string> archives;  // install-relative, Unreal mount order
  bool content_paks_archives = false;
  bool content_dir = false;
  bool content_has_file = false;
};

// Walk at most three directory levels below the install root (the real UE
// payload tree: Content/Paks, Engine/Content/Paks, <Project>/Content/Paks).
// Archives deeper in unrelated folders are not engine payload. A .pak/.utoc/
// .ucas at the top level or beside the exe (a pak-only drop with no Content
// dir) is still valid payload; a bare top-level .pak alone is not engine
// evidence (that stays the universal guest's job).
unreal_payload_scan scan_unreal_payload(const std::string& base_dir,
                                        const std::string& exe_rel) {
  unreal_payload_scan result;
  if (base_dir.empty()) return result;
  namespace fs = std::filesystem;
  const std::string exe_dir = normalized_rel(parent_directory(exe_rel));
  struct walk_entry {
    std::string full;
    std::string rel;
    int depth;
  };
  std::vector<walk_entry> stack;
  stack.push_back({base_dir, {}, 0});
  while (!stack.empty()) {
    walk_entry cur = std::move(stack.back());
    stack.pop_back();
    if (cur.depth > 3) continue;
    std::error_code ec;
    fs::directory_iterator it(cur.full,
                              fs::directory_options::skip_permission_denied, ec);
    if (ec) continue;
    for (const auto& de : it) {
      const std::string name = de.path().filename().string();
      if (name.empty() || name == "." || name == ".." || name == "__MACOSX")
        continue;
      const std::string rel = cur.rel.empty() ? name : cur.rel + "/" + name;
      std::error_code type_ec;
      if (de.is_directory(type_ec)) {
        if (lower_str(name) == "content") result.content_dir = true;
        if (cur.depth < 3)
          stack.push_back({de.path().string(), rel, cur.depth + 1});
        continue;
      }
      std::error_code file_ec;
      if (!de.is_regular_file(file_ec)) continue;
      const std::vector<std::string> parts = path_components_lower(rel);
      for (const auto& part : parts) {
        if (part == "content") {
          result.content_has_file = true;
          break;
        }
      }
      if (!is_unreal_archive_name(name)) continue;
      const std::vector<std::string> dir_parts(parts.begin(),
                                               parts.size() > 0 ? parts.end() - 1
                                                                : parts.end());
      const bool under_content_paks =
          has_adjacent_component(dir_parts, "content", "paks");
      const std::string parent_norm = normalized_rel(parent_directory(rel));
      const bool top_level =
          dir_parts.size() <= 1 || parent_norm == exe_dir;
      if (!under_content_paks && !top_level) continue;
      if (under_content_paks) result.content_paks_archives = true;
      result.archives.push_back(rel);
    }
  }
  // Unreal's pak platform file mounts archives in filename order.
  std::sort(result.archives.begin(), result.archives.end(),
            [](const std::string& a, const std::string& b) {
              const std::string ba = base_name_lower(a);
              const std::string bb = base_name_lower(b);
              if (ba != bb) return ba < bb;
              const std::string la = lower_str(a), lb = lower_str(b);
              if (la != lb) return la < lb;
              return a < b;
            });
  return result;
}

struct unreal_setting_kv {
  std::string key;
  std::string value;
};

// Every key trt_engine_write_user_settings writes. The scalability block is
// pinned Low/Medium (0 = Low, 1 = Medium) and sg.ResolutionQuality is scaled
// to 75% so the 5 GB Dev-Mode budget is not spent on 4K buffers.
std::vector<unreal_setting_kv> unreal_user_settings_keys(int width, int height,
                                                         bool fullscreen) {
  const int mode = fullscreen ? 0 : 2;  // 0 = fullscreen, 2 = windowed
  const std::string w = std::to_string(width);
  const std::string h = std::to_string(height);
  const std::string m = std::to_string(mode);
  return {
      {"bUseVSync", "False"},
      {"ResolutionSizeX", w},
      {"ResolutionSizeY", h},
      {"LastUserConfirmedResolutionSizeX", w},
      {"LastUserConfirmedResolutionSizeY", h},
      {"WindowPosX", "-1"},
      {"WindowPosY", "-1"},
      {"FullscreenMode", m},
      {"LastConfirmedFullscreenMode", m},
      {"PreferredFullscreenMode", m},
      {"Version", "5"},
      {"sg.ResolutionQuality", "75"},
      {"sg.ViewDistanceQuality", "0"},
      {"sg.AntiAliasingQuality", "0"},
      {"sg.ShadowQuality", "0"},
      {"sg.GlobalIlluminationQuality", "0"},
      {"sg.ReflectionQuality", "0"},
      {"sg.PostProcessQuality", "1"},
      {"sg.TextureQuality", "1"},
      {"sg.EffectsQuality", "1"},
      {"sg.FoliageQuality", "0"},
      {"sg.ShadingQuality", "0"},
  };
}

std::string unreal_user_settings_ini(const std::vector<unreal_setting_kv>& keys) {
  std::string out = "[/Script/Engine.GameUserSettings]\n";
  for (const auto& kv : keys) out += kv.key + "=" + kv.value + "\n";
  return out;
}

std::string unreal_user_settings_keylog(
    const std::vector<unreal_setting_kv>& keys) {
  std::string out;
  for (const auto& kv : keys) {
    if (!out.empty()) out += ", ";
    out += kv.key + "=" + kv.value;
  }
  return out;
}

bool file_contains_d3d12_only_token(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  char buf[65536];
  in.read(buf, sizeof(buf));
  const size_t n = static_cast<size_t>(in.gcount());
  const std::string text = lower_str(std::string(buf, n));
  std::string compact;
  compact.reserve(text.size());
  for (char c : text) {
    if (c == ' ' || c == '\t' || c == '\r') continue;
    compact += c;
  }
  static const char* const k_tokens[] = {
      "d3d12only=true", "d3d12only=1",
      "requiresd3d12=true", "requiresd3d12=1",
      "r.defaultfeature.raytracing=1", "r.raytracing=1",
      "r.nanite=1", "r.defaultfeature.nanite=1",
      "defaultgraphicsapi=d3d12", "preferredgraphicsapi=d3d12",
  };
  for (const char* token : k_tokens) {
    if (compact.find(token) != std::string::npos) return true;
  }
  return false;
}

// A UE project can pin the D3D12 RHI (ray tracing, Nanite, an explicit
// PreferredGraphicsAPI). Only then is D3D11 not available to force.
bool unreal_project_requires_d3d12(const std::string& base_dir,
                                   const std::vector<std::string>& files) {
  if (base_dir.empty()) return false;
  for (const auto& rel : files) {
    const std::string norm = normalized_rel(rel);
    if (norm.find("engine.ini") == std::string::npos) continue;
    if (norm.find("config/") == std::string::npos) continue;
    if (file_contains_d3d12_only_token(path_join(base_dir, rel))) return true;
  }
  return false;
}

// Import-module names (already lower-case). Substring match on the vendor
// name; VAC is exact-stem only ("vac" as a substring false-positives on
// unrelated modules, and user-mode VAC alone is not a kernel blocker).
bool anti_cheat_module_lower(const std::string& m) {
  static const char* const k_names[] = {
      "easyanticheat", "battleye", "beclient",   "vanguard",
      "ricochet",      "xigncode", "nprotect",   "gameguard",
      "punkbuster",    "fairfight",
  };
  if (contains_any(m, k_names, sizeof(k_names) / sizeof(k_names[0])))
    return true;
  const std::string stem = stem_of(base_name_lower(m));
  return stem == "vac" || stem == "pbcl" || stem == "pbsv" ||
         stem == "pnkbstr" || stem.rfind("pnkbstra", 0) == 0 ||
         stem.rfind("pnkbstrb", 0) == 0;
}

// Install-folder files: helper exes, services and kernel drivers shipped
// beside the game (EasyAntiCheat_Setup.exe, BEService.exe/BEDaisy.sys,
// vgc.exe/vgk.sys, XIGNCODE3.xem, GameGuard.des, ...). Exact-stem matches
// for the short Vanguard names so unrelated files cannot trip them.
bool anti_cheat_file_lower(const std::string& rel_lower) {
  const std::string base = base_name_lower(rel_lower);
  // Helpers/services/drivers only: a data file that merely mentions a
  // vendor (vanguard_level.pak, battleye_splash.png) is not anti-cheat.
  if (!ends_with_ci(base, ".exe") && !ends_with_ci(base, ".dll") &&
      !ends_with_ci(base, ".sys") && !ends_with_ci(base, ".xem") &&
      !ends_with_ci(base, ".des"))
    return false;
  static const char* const k_names[] = {
      "easyanticheat", "battleye",  "beservice", "beclient", "bedaisy",
      "vanguard",      "ricochet",  "xigncode",  "nprotect", "gameguard",
      "punkbuster",    "pnkbstr",   "fairfight",
  };
  if (contains_any(base, k_names, sizeof(k_names) / sizeof(k_names[0])))
    return true;
  const std::string stem = stem_of(base);
  return stem == "vgc" || stem == "vgk" || stem == "pbcl" || stem == "pbsv";
}

// Protector section names on the main exe (already lower-case). Only
// high-confidence signatures: a false NOT SUPPORTED is its own honesty bug,
// so generic packer sections (.upx0 and friends) are deliberately absent.
bool copy_protection_section_lower(const std::string& section) {
  static const char* const k_prefixes[] = {
      ".vmp",     // VMProtect (.vmp0/.vmp1/.vmp2)
      ".themida", ".winlicense",  // Themida / WinLicense
      ".enigma",  // Enigma Protector (.enigma1/.enigma2)
      ".securom", ".denuvo", ".sforce",  // SecuROM / Denuvo / StarForce
      ".armadillo",
  };
  for (const char* p : k_prefixes)
    if (section.rfind(p, 0) == 0) return true;
  return false;
}

// Protector binaries in the folder. Restricted to executable/driver
// extensions so a readme mentioning a protector cannot block a title.
bool copy_protection_file_lower(const std::string& rel_lower) {
  const std::string base = base_name_lower(rel_lower);
  if (!ends_with_ci(base, ".dll") && !ends_with_ci(base, ".exe") &&
      !ends_with_ci(base, ".sys"))
    return false;
  static const char* const k_names[] = {
      "denuvo", "vmprotect", "themida", "winlicense", "securom",
      "starforce", "safedisc", "secdrv",
  };
  return contains_any(base, k_names, sizeof(k_names) / sizeof(k_names[0]));
}

bool directplay_module_lower(const std::string& m) {
  const std::string base = base_name_lower(m);
  return base == "dplayx.dll" || base == "dplay.dll" ||
         base == "dpnet.dll" || base == "dpnhpast.dll" ||
         base == "dpvoice.dll" || base == "dpnlobby.dll";
}

bool directmusic_module_lower(const std::string& m) {
  const std::string base = base_name_lower(m);
  return base == "dmusic.dll" || base == "dmsynth.dll" ||
         base == "dmloader.dll" || base == "dmime.dll" ||
         base == "dmstyle.dll" || base == "dmband.dll" ||
         base == "dmcompos.dll" || base == "dmusic32.dll" ||
         base == "dmscript.dll";
}

// DirectShow family (R5 slice 1): import names only; CoCreateInstance-only
// titles are named by the bridge's CLSID personalities at call time.
// R11 net services: sensapi/rasapi32 are notes (the title runs;
// connectivity answers are named-unknown / truthful-empty),
// httpapi/websocket carry a named reason (self-hosting and the
// Win32 WebSocket service are unsupported). None is a blocker:
// titles commonly degrade to offline/single-player.
bool net_probe_module_lower(const std::string& m) {
  const std::string base = base_name_lower(m);
  return base == "sensapi.dll" || base == "rasapi32.dll";
}

bool net_services_module_lower(const std::string& m) {
  const std::string base = base_name_lower(m);
  return base == "httpapi.dll" || base == "websocket.dll";
}

bool directshow_module_lower(const std::string& m) {
  const std::string base = base_name_lower(m);
  return base == "quartz.dll" || base == "devenum.dll" ||
         base == "strmiids.dll" || base == "qcap.dll" ||
         base == "qedit.dll" || base == "amstream.dll" ||
         base == "msdmo.dll";
}

// Build version for the verdict staleness stamp; set by the host.
std::string g_preflight_build_version;

const char* import_probe_name(trt_import_probe probe) {
  switch (probe) {
    case trt_import_probe::runtime_resolution: return "runtime_resolution";
    case trt_import_probe::bundled: return "bundled";
    case trt_import_probe::invalid_image: return "invalid_image";
    case trt_import_probe::wrong_architecture: return "wrong_architecture";
    case trt_import_probe::scan_limit: return "scan_limit";
  }
  return "unknown";
}

// ---- Knowledge layer: the game-needs database (data/game-needs.json,
// generated into gen_game_needs.inc by tools/gen_game_needs.py). Records
// carry what the import table cannot show: the runtime families a title
// needs, the bridge shims that service them, and anti-cheat that is not
// visible as an import of the main executable.
struct trt_needs_row {
  const char* key;
  const char* engine_detail;
  const char* scripting;
  const char* name;
  int anticheat;
  const char* runtimes;
  const char* shims;
  const char* notes;
  uint32_t appid;
  const char* sources;
  const char* aliases;
  const char* dll_overrides;  // csv "module:bridge"
  const char* env_flags;      // csv "KEY=VALUE"
  int tfx_upscale;
  const char* tfx_mode;
  uint32_t tfx_internal_width;
  uint32_t tfx_internal_height;
  int tfx_fg_enabled;
  const char* tfx_fg_depth;
  const char* tfx_fg_reason;
};
struct trt_runtime_row {
  const char* runtime;
  const char* modules;  // comma-separated module names
};
struct trt_engine_needs_row {
  int engine_type;
  const char* runtimes;  // comma-separated runtime ids
  const char* shims;     // comma-separated module:bridge pairs
  const char* notes;
  int tfx_fg_enabled;
  const char* tfx_fg_depth;
  const char* tfx_fg_reason;
};
#include "gen_game_needs.inc"

static std::string needs_normalize(const char* s) {
  std::string out;
  if (!s) return out;
  for (const char* p = s; *p; ++p) {
    char c = *p;
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out += c;
  }
  return out;
}

static bool needs_key_matches(const trt_needs_row& row, const std::string& key) {
  if (key == row.key) return true;
  std::string_view list(row.aliases);
  while (!list.empty()) {
    const auto end = list.find(',');
    if (key == list.substr(0, end)) return true;
    if (end == std::string_view::npos) break;
    list.remove_prefix(end + 1);
  }
  return false;
}

extern "C" bool trt_game_needs_lookup_for_app(uint32_t appid, const char* game_name,
                                              const char* exe_name, trt_game_needs* out) {
  if (!out) return false;
  *out = trt_game_needs{};
  // Live feed first (0.2.42.0): a fetched record wins over the baked table
  // for the same title, and titles only in the feed resolve at all.
  if (trt_needs_live_lookup(appid, game_name, exe_name, out)) return true;
  const trt_needs_row* hit = nullptr;
  if (appid) {
    for (const auto& row : k_game_needs) {
      if (row.appid == appid) { hit = &row; break; }
    }
    if (!hit) return false;
  }
  std::string key = hit ? std::string{} : needs_normalize(game_name);
  if (!key.empty()) {
    for (int i = 0; i < k_game_needs_count; ++i) {
      if (needs_key_matches(k_game_needs[i], key)) { hit = &k_game_needs[i]; break; }
    }
  }
  if (!hit && exe_name) {
    std::string stem = exe_name;
    size_t slash = stem.find_last_of("/\\");
    if (slash != std::string::npos) stem = stem.substr(slash + 1);
    size_t dot = stem.find_last_of('.');
    if (dot != std::string::npos) stem = stem.substr(0, dot);
    key = needs_normalize(stem.c_str());
    if (!key.empty()) {
      for (int i = 0; i < k_game_needs_count; ++i) {
        if (needs_key_matches(k_game_needs[i], key)) { hit = &k_game_needs[i]; break; }
      }
    }
  }
  if (!hit) return false;
  out->found = true;
  out->engine_detail = hit->engine_detail;
  out->scripting = hit->scripting;
  out->anticheat = hit->anticheat != 0;
  out->runtimes = hit->runtimes;
  out->shims = hit->shims;
  out->notes = hit->notes;
  out->sources = hit->sources;
  out->dll_overrides = hit->dll_overrides;
  out->env_flags = hit->env_flags;
  out->tfx_upscale = hit->tfx_upscale != 0;
  out->tfx_mode = (hit->tfx_mode && hit->tfx_mode[0]) ? hit->tfx_mode : "auto";
  out->tfx_internal_width = hit->tfx_internal_width;
  out->tfx_internal_height = hit->tfx_internal_height;
  out->tfx_fg_enabled = hit->tfx_fg_enabled != 0;
  out->tfx_fg_depth = (hit->tfx_fg_depth && hit->tfx_fg_depth[0]) ? hit->tfx_fg_depth : "flow-only";
  out->tfx_fg_reason = hit->tfx_fg_reason ? hit->tfx_fg_reason : "";
  return true;
}

extern "C" bool trt_game_needs_lookup(const char* game_name, const char* exe_name,
                                      trt_game_needs* out) {
  return trt_game_needs_lookup_for_app(0, game_name, exe_name, out);
}

// One profile.json writer: the synthesizer calls it once, the launch preflight
// calls it again with the verdict attached, so the file the user reads always
// matches the profile the launch used.
bool write_profile_json(const std::string& base_dir,
                        const trt_engine_profile* p,
                        const trt_preflight_report* rep) {
  if (base_dir.empty()) return false;
  const std::string meta_dir = path_join(base_dir, ".tiramisu");
  if (!dir_exists(meta_dir) && !make_directory(meta_dir)) return false;
  const std::string path = path_join(meta_dir, "profile.json");
  FILE* pf = fopen(path.c_str(), "w");
  if (!pf) return false;
  fprintf(pf, "{\n");
  fprintf(pf, "  \"game\": \"%s\",\n", json_escape(p->game_name).c_str());
  fprintf(pf, "  \"engine\": \"%s\",\n",
          json_escape(trt_engine_type_name(p->engine_type)).c_str());
  fprintf(pf, "  \"architecture\": \"%s\",\n",
          p->is_managed ? "Managed (.NET)"
                        : (p->is_pe32 ? "PE32 (x86)"
                                      : (p->is_pe64 ? "PE64 (x64)" : "unknown")));
  fprintf(pf, "  \"pe_scanned\": %s,\n", p->pe_scanned ? "true" : "false");
  fprintf(pf, "  \"main_exe\": \"%s\",\n", json_escape(p->main_exe_rel).c_str());
  fprintf(pf, "  \"graphics\": \"%s\",\n",
          json_escape(trt_graphics_api_name(p->preferred_gfx)).c_str());
  fprintf(pf, "  \"audio\": \"%s\",\n",
          json_escape(trt_audio_middleware_name(p->preferred_audio)).c_str());
  fprintf(pf, "  \"steam_appid\": %u,\n", p->steam_appid);
  fprintf(pf, "  \"steam_appid_synthesized\": false,\n");
  fprintf(pf, "  \"has_steam\": %s,\n", p->has_steam ? "true" : "false");
  fprintf(pf, "  \"universal_flags\": %u,\n", p->universal_flags);
  fprintf(pf, "  \"default_input_mode\": \"%s\",\n",
          json_escape(p->default_input_mode.empty() ? "auto" : p->default_input_mode).c_str());
  fprintf(pf, "  \"screen\": { \"width\": %d, \"height\": %d, \"fullscreen\": %s },\n",
          p->screen_width, p->screen_height, p->fullscreen ? "true" : "false");
  if (p->engine_type == TRT_ENGINE_UNREAL) {
    // Record every Unreal-specific synthesis decision: the shipping-exe
    // selection, the D3D11-forcing choice, the payload mount order and the
    // full key list written into GameUserSettings.ini.
    const unreal_payload_scan unreal_payload =
        scan_unreal_payload(p->game_dir, p->main_exe_rel);
    const std::string exe_stem =
        stem_of(base_name_lower(p->main_exe_rel));
    const bool shipping = is_unreal_shipping_stem(exe_stem);
    const bool dx11_forced =
        std::find(p->cmdline_args.begin(), p->cmdline_args.end(), "-dx11") !=
        p->cmdline_args.end();
    const bool d3d12_only =
        std::find(p->cmdline_args.begin(), p->cmdline_args.end(), "-d3d12") !=
        p->cmdline_args.end();
    const bool no_hmd =
        std::find(p->cmdline_args.begin(), p->cmdline_args.end(), "-nohmd") !=
        p->cmdline_args.end();
    const bool no_vsync =
        std::find(p->cmdline_args.begin(), p->cmdline_args.end(), "-novsync") !=
        p->cmdline_args.end();
    fprintf(pf,
            "  \"unreal\": { \"shipping_exe\": %s, \"d3d11_forced\": %s, "
            "\"d3d12_only\": %s, \"no_hmd\": %s, \"no_vsync\": %s, "
            "\"content_paks\": %s, \"mount_order\": [",
            shipping ? "true" : "false", dx11_forced ? "true" : "false",
            d3d12_only ? "true" : "false", no_hmd ? "true" : "false",
            no_vsync ? "true" : "false",
            unreal_payload.content_paks_archives ? "true" : "false");
    for (size_t i = 0; i < unreal_payload.archives.size(); ++i) {
      fprintf(pf, "%s\"%s\"", i ? ", " : "",
              json_escape(unreal_payload.archives[i]).c_str());
    }
    const std::vector<unreal_setting_kv> keys =
        unreal_user_settings_keys(p->screen_width, p->screen_height,
                                  p->fullscreen);
    fprintf(pf,
            "], \"user_settings\": { \"config_dir\": \"Saved/Config/WindowsNoEditor\", "
            "\"path\": \"Saved/Config/WindowsNoEditor/GameUserSettings.ini\", "
            "\"keys\": [");
    for (size_t i = 0; i < keys.size(); ++i) {
      const std::string pair = keys[i].key + "=" + keys[i].value;
      fprintf(pf, "%s\"%s\"", i ? ", " : "", json_escape(pair).c_str());
    }
    fprintf(pf, "] } },\n");
  }
  fprintf(pf,
          "  \"tfx\": { \"upscale\": %s, \"mode\": \"%s\", "
          "\"internal_width\": %d, \"internal_height\": %d },\n",
          p->needs_tfx_upscale ? "true" : "false",
          json_escape(p->needs_tfx_mode.empty() ? "auto" : p->needs_tfx_mode).c_str(),
          p->needs_tfx_internal_width, p->needs_tfx_internal_height);
  fprintf(pf,
          "  \"tfx_fg\": { \"enabled\": %s, \"depth\": \"%s\", \"reason\": \"%s\" },\n",
          p->needs_tfx_fg_enabled ? "true" : "false",
          json_escape(p->needs_tfx_fg_depth.empty() ? "flow-only" : p->needs_tfx_fg_depth).c_str(),
          json_escape(p->needs_tfx_fg_reason).c_str());
  fprintf(pf, "  \"payload_complete\": %s,\n", p->payload_complete ? "true" : "false");
  fprintf(pf, "  \"missing_payload\": [");
  for (size_t i = 0; i < p->missing_payload.size(); ++i) {
    fprintf(pf, "%s\"%s\"", i ? ", " : "", json_escape(p->missing_payload[i]).c_str());
  }
  fprintf(pf, "],\n");
  fprintf(pf, "  \"imports\": [");
  for (size_t i = 0; i < p->imported_modules.size(); ++i) {
    fprintf(pf, "%s\"%s\"", i ? ", " : "", json_escape(p->imported_modules[i]).c_str());
  }
  fprintf(pf, "],\n");
  fprintf(pf, "  \"anti_cheat_files\": [");
  for (size_t i = 0; i < p->anti_cheat_files.size(); ++i) {
    fprintf(pf, "%s\"%s\"", i ? ", " : "",
            json_escape(p->anti_cheat_files[i]).c_str());
  }
  fprintf(pf, "],\n");
  fprintf(pf, "  \"copy_protection_markers\": [");
  for (size_t i = 0; i < p->copy_protection_markers.size(); ++i) {
    fprintf(pf, "%s\"%s\"", i ? ", " : "",
            json_escape(p->copy_protection_markers[i]).c_str());
  }
  fprintf(pf, "],\n");
  if (p->import_roles_scanned) {
    fprintf(pf, "  \"startup_imports\": [");
    for (size_t i = 0; i < p->startup_modules.size(); ++i) {
      fprintf(pf, "%s\"%s\"", i ? ", " : "", json_escape(p->startup_modules[i]).c_str());
    }
    fprintf(pf, "],\n");
  }
  if (p->import_roles_scanned) {
    fprintf(pf, "  \"dependencies\": [");
    bool first = true;
    for (const auto& dependency : p->dependencies) {
      const char* contract = trt_apiset_target(dependency.module.c_str());
      const char* target = contract ? contract : dependency.module.c_str();
      const char* provider = "runtime_resolution";
      if (dependency.probe == trt_import_probe::bundled) provider = "bundled_candidate";
      else if (trt_runtime_depot_has_source(target)) provider = "directx_june_2010";
      else {
        switch (trt_module_catalog_route(target)) {
          case TRT_ROUTE_BUILTIN: provider = "bridge_candidate"; break;
          case TRT_ROUTE_SYSTEM: provider = "host_candidate"; break;
          case TRT_ROUTE_STUB: provider = "placeholder"; break;
          default: break;
        }
      }
      fprintf(pf, "%s\n    {\"requester\":\"%s\",\"module\":\"%s\","
                  "\"candidate\":\"%s\",\"startup\":%s,\"probe\":\"%s\","
                  "\"provider\":\"%s\",\"api_set_target\":\"%s\"}",
              first ? "" : ",", json_escape(dependency.requester).c_str(),
              json_escape(dependency.module).c_str(),
              json_escape(dependency.candidate).c_str(),
              dependency.startup ? "true" : "false", import_probe_name(dependency.probe),
              provider, contract ? contract : "");
      first = false;
    }
    fprintf(pf, "%s],\n  \"dependency_edges_omitted\": %zu,\n",
            first ? "" : "\n  ", p->dependency_edges_omitted);
  }
  fprintf(pf, "  \"graphics_from_delay_imports\": %s,\n",
          p->graphics_from_delay_imports ? "true" : "false");
  fprintf(pf, "  \"shims\": [");
  for (size_t i = 0; i < p->synthetic_shims.size(); ++i) {
    fprintf(pf, "%s\"%s\"", i ? ", " : "", json_escape(p->synthetic_shims[i]).c_str());
  }
  fprintf(pf, "],\n");
  fprintf(pf, "  \"needs\": {\"engine_detail\": \"%s\", \"anticheat\": %s, \"runtimes\": [",
          json_escape(p->needs_engine_detail).c_str(),
          p->needs_anticheat ? "true" : "false");
  for (size_t i = 0; i < p->needs_runtimes.size(); ++i) {
    fprintf(pf, "%s\"%s\"", i ? ", " : "",
            json_escape(p->needs_runtimes[i]).c_str());
  }
  fprintf(pf, "], \"bridge_hints\": [");
  for (size_t i = 0; i < p->needs_bridge_hints.size(); ++i) {
    fprintf(pf, "%s\"%s\"", i ? ", " : "", json_escape(p->needs_bridge_hints[i]).c_str());
  }
  fprintf(pf, "], \"sources\": [");
  for (size_t i = 0; i < p->needs_sources.size(); ++i) {
    fprintf(pf, "%s\"%s\"", i ? ", " : "", json_escape(p->needs_sources[i]).c_str());
  }
  fprintf(pf, "], \"dll_overrides\": [");
  for (size_t i = 0; i < p->needs_dll_overrides.size(); ++i) {
    fprintf(pf, "%s\"%s\"", i ? ", " : "", json_escape(p->needs_dll_overrides[i]).c_str());
  }
  fprintf(pf, "], \"env_flags\": [");
  for (size_t i = 0; i < p->needs_env_flags.size(); ++i) {
    fprintf(pf, "%s\"%s\"", i ? ", " : "", json_escape(p->needs_env_flags[i]).c_str());
  }
  fprintf(pf, "], \"tfx_upscale\": %s, \"tfx_mode\": \"%s\", "
              "\"tfx_internal_width\": %d, \"tfx_internal_height\": %d, "
              "\"tfx_fg_enabled\": %s, \"tfx_fg_depth\": \"%s\", \"tfx_fg_reason\": \"%s\"},\n",
          p->needs_tfx_upscale ? "true" : "false",
          json_escape(p->needs_tfx_mode.empty() ? "auto" : p->needs_tfx_mode).c_str(),
          p->needs_tfx_internal_width, p->needs_tfx_internal_height,
          p->needs_tfx_fg_enabled ? "true" : "false",
          json_escape(p->needs_tfx_fg_depth.empty() ? "flow-only" : p->needs_tfx_fg_depth).c_str(),
          json_escape(p->needs_tfx_fg_reason).c_str());
  fprintf(pf, "  \"synthesized_modules\": [");
  for (size_t i = 0; i < p->synthesized_modules.size(); ++i) {
    fprintf(pf, "%s\"%s\"", i ? ", " : "",
            json_escape(p->synthesized_modules[i]).c_str());
  }
  fprintf(pf, "],\n");
  fprintf(pf, "  \"cmdline\": [");
  for (size_t i = 0; i < p->cmdline_args.size(); ++i) {
    fprintf(pf, "%s\"%s\"", i ? ", " : "", json_escape(p->cmdline_args[i]).c_str());
  }
  fprintf(pf, "],\n");
  if (!rep) {
    fprintf(pf, "  \"preflight\": null\n");
  } else {
    fprintf(pf, "  \"preflight\": {\n");
    fprintf(pf, "    \"runnable\": %s,\n", rep->runnable ? "true" : "false");
    fprintf(pf, "    \"blockers\": %u,\n", rep->blockers);
    fprintf(pf, "    \"codes\": [");
    bool first = true;
    for (unsigned b = 1; b; b <<= 1) {
      if (!(rep->blockers & b)) continue;
      fprintf(pf, "%s\"%s\"", first ? "" : ", ",
              json_escape(trt_preflight_blocker_name(b)).c_str());
      first = false;
    }
    fprintf(pf, "],\n");
    fprintf(pf, "    \"lines\": [");
    for (size_t i = 0; i < rep->lines.size(); ++i) {
      fprintf(pf, "%s\"%s\"", i ? ", " : "", json_escape(rep->lines[i]).c_str());
    }
    fprintf(pf, "],\n");
    fprintf(pf, "    \"notes\": [");
    for (size_t i = 0; i < rep->notes.size(); ++i) {
      fprintf(pf, "%s\"%s\"", i ? ", " : "", json_escape(rep->notes[i]).c_str());
    }
    fprintf(pf, "],\n");
    // Staleness stamp: what this verdict was judged against. The library
    // scan expires and rescans a stored verdict whose exe (size+mtime),
    // Tiramisu build, needs-feed generation, or detector version no longer
    // matches, instead of showing a stale badge until first launch.
    uint64_t exe_size = 0;
    int64_t exe_mtime = 0;
    {
      const std::string exe_path =
          !p->main_exe_abs.empty()
              ? p->main_exe_abs
              : path_join(p->game_dir, p->main_exe_rel);
      std::error_code ec;
      const auto sz = std::filesystem::file_size(exe_path, ec);
      if (!ec) exe_size = static_cast<uint64_t>(sz);
      const auto mt = std::filesystem::last_write_time(exe_path, ec);
      if (!ec)
        exe_mtime = static_cast<int64_t>(mt.time_since_epoch().count());
    }
    fprintf(pf,
            "    \"stamp\": {\"exe\": \"%s\", \"exe_size\": %llu, "
            "\"exe_mtime\": %lld, \"build\": \"%s\", \"feed\": \"%s\", "
            "\"detector\": %u}\n  }\n",
            json_escape(p->main_exe_rel).c_str(),
            static_cast<unsigned long long>(exe_size),
            static_cast<long long>(exe_mtime),
            json_escape(g_preflight_build_version).c_str(),
            json_escape(trt_needs_live_generation()).c_str(),
            trt_verdict_detector_version);
  }
  fprintf(pf, "}\n");
  fclose(pf);
  return true;
}

// Recursive directory creation for a host path (`drive_c` may not exist yet on
// a first launch). Separators are the host's own.
bool make_dirs(const std::string& path) {
  if (path.empty()) return false;
  if (dir_exists(path)) return true;
  std::string cur;
  cur.reserve(path.size());
  for (size_t i = 0; i < path.size(); ++i) {
    const char c = path[i];
    cur += c;
    const bool at_sep = (c == '/' || c == '\\');
    if (!at_sep && i + 1 != path.size()) continue;
    std::string prefix = cur;
    while (!prefix.empty() && (prefix.back() == '/' || prefix.back() == '\\'))
      prefix.pop_back();
    if (prefix.empty()) continue;
    if (prefix.size() == 2 && prefix[1] == ':') continue;  // drive root
    if (!dir_exists(prefix)) make_directory(prefix);
  }
  return dir_exists(path);
}

bool is_junk_executable(const std::string& name) {
  std::string s = lower_str(name);
  return s.find("unitycrashhandler") != std::string::npos ||
         s.find("crashreport") != std::string::npos ||
         s.find("crashpad") != std::string::npos ||
         s.find("ueprereq") != std::string::npos ||
         s.find("ue4prereq") != std::string::npos ||
         s.find("ue5prereq") != std::string::npos ||
         s.find("vcredist") != std::string::npos ||
         s.find("vc_redist") != std::string::npos ||
         s.find("dxsetup") != std::string::npos ||
         s.find("dxwebsetup") != std::string::npos ||
         s.find("dotnet") != std::string::npos ||
         s.find("setup") != std::string::npos ||      // installers, not games
         s.find("install") != std::string::npos ||
         s.find("unins0") != std::string::npos ||
         s.find("uninstall") != std::string::npos ||
         s.find("easyanticheat") != std::string::npos ||
         s.find("battleye") != std::string::npos ||
         s.find("beservice") != std::string::npos ||
         s.find("vanguard") != std::string::npos ||
         s.find("ricochet") != std::string::npos ||
         s.find("xigncode") != std::string::npos ||
         s.find("nprotect") != std::string::npos ||
         s.find("gameguard") != std::string::npos ||
         s.find("punkbuster") != std::string::npos;
}

// ---------------------------------------------------------------------------
// Read-only whole-file mapping: a 500 MB game exe is inspected without copying
// it, and every access is bounds-checked so a truncated/hostile PE cannot read
// past the mapping.
// ---------------------------------------------------------------------------
// Reads only the requested file ranges. PE file offsets can lie beyond the
// signature scan windows, even when the corresponding RVAs are small.
class scan_file {
 public:
  explicit scan_file(const std::string& path)
      : stream_(path, std::ios::binary | std::ios::ate) {
    const auto end = stream_.tellg();
    if (end > 0) size_ = static_cast<uint64_t>(end);
  }

  uint64_t size() const { return size_; }

  bool read(uint64_t offset, void* out, size_t length) {
    if (!length) return true;
    if (offset > size_ || length > size_ - offset) return false;
    stream_.clear();
    stream_.seekg(static_cast<std::streamoff>(offset));
    return static_cast<bool>(stream_.read(static_cast<char*>(out),
                                          static_cast<std::streamsize>(length)));
  }

 private:
  std::ifstream stream_;
  uint64_t size_ = 0;
};

struct pe_scan {
  bool ok = false;
  bool is_pe32 = false;
  bool is_pe64 = false;
  bool is_managed = false;
  bool is_guest_exe = false;
  uint16_t subsystem = 0;
  uint16_t machine = 0;
  std::vector<std::string> modules;  // lower-case, unique, sorted
  std::vector<std::string> startup_modules;
  std::vector<std::string> section_names;  // lower-case PE section names
};

struct file_range {
  uint64_t offset = 0;
  uint64_t length = 0;
};

file_range pe_file_range(const std::vector<trt_section_header>& sections,
                         uint32_t headers_size, uint64_t file_size,
                         uint32_t rva) {
  if (rva < headers_size && rva < file_size)
    return {rva, std::min<uint64_t>(headers_size, file_size) - rva};
  for (const auto& section : sections) {
    if (rva < section.virtual_address) continue;
    const uint32_t delta = rva - section.virtual_address;
    if (delta >= section.size_of_raw_data) continue;
    const uint64_t offset = uint64_t(section.pointer_to_raw_data) + delta;
    if (offset >= file_size) continue;
    return {offset, std::min<uint64_t>(section.size_of_raw_data - delta,
                                       file_size - offset)};
  }
  return {};
}

bool scan_pe_file(const std::string& path, pe_scan* out) {
  scan_file file(path);
  trt_dos_header dos{};
  if (!file.read(0, &dos, sizeof(dos)) || dos.e_magic != 0x5a4d) return false;
  const uint64_t nt = dos.e_lfanew;
  uint32_t signature = 0;
  trt_file_header header{};
  if (!file.read(nt, &signature, sizeof(signature)) || signature != 0x00004550u ||
      !file.read(nt + sizeof(signature), &header, sizeof(header))) return false;

  const uint64_t opt_offset = nt + sizeof(signature) + sizeof(header);
  uint16_t magic = 0;
  if (header.size_of_optional_header < sizeof(magic) ||
      !file.read(opt_offset, &magic, sizeof(magic))) return false;
  const bool pe32 = magic == TRT_PE_OPT32_MAGIC;
  const bool pe64 = magic == 0x020b;
  if (!pe32 && !pe64) return false;
  const size_t dirs_offset = pe32 ? TRT_PE32_OPT_DIRS_OFF : TRT_PE64_OPT_DIRS_OFF;
  if (header.size_of_optional_header < dirs_offset) return false;

  uint32_t headers_size = 0, dir_count = 0;
  uint64_t image_base = 0;
  if (pe32) {
    uint32_t base32 = 0;
    if (!file.read(opt_offset + 28, &base32, sizeof(base32))) return false;
    image_base = base32;
  } else {
    if (!file.read(opt_offset + 24, &image_base, sizeof(image_base))) return false;
  }
  if (!file.read(opt_offset + 60, &headers_size, sizeof(headers_size)) ||
      !file.read(opt_offset + dirs_offset - sizeof(dir_count), &dir_count,
                 sizeof(dir_count)) ||
      !file.read(opt_offset + 68, &out->subsystem, sizeof(out->subsystem)))
    return false;
  const size_t known_count = std::min<size_t>(dir_count, TRT_PE_NUM_DIRECTORIES);
  if (known_count > (header.size_of_optional_header - dirs_offset) /
                        sizeof(trt_data_directory)) return false;
  trt_data_directory dirs[TRT_PE_NUM_DIRECTORIES]{};
  if (!file.read(opt_offset + dirs_offset, dirs, known_count * sizeof(dirs[0])))
    return false;

  const uint64_t section_offset = opt_offset + header.size_of_optional_header;
  // The Windows image loader limits PE images to 96 sections.
  if (header.number_of_sections > 96 || section_offset > file.size()) return false;
  std::vector<trt_section_header> sections(header.number_of_sections);
  if (!file.read(section_offset, sections.data(),
                 sections.size() * sizeof(trt_section_header))) return false;

  for (const auto& section : sections) {
    std::string name;
    for (int i = 0; i < 8 && section.name[i]; ++i)
      name += lower_char(static_cast<char>(section.name[i]));
    if (!name.empty()) out->section_names.push_back(name);
  }
  out->machine = header.machine;
  out->is_pe32 = pe32;
  out->is_pe64 = pe64;
  out->is_guest_exe = !(header.characteristics & 0x2000u) &&
                      header.machine == (pe32 ? TRT_PE_MACHINE_I386 : TRT_PE_MACHINE_X64);
  out->is_managed = dirs[TRT_PE_DIR_COM_DESCRIPTOR].virtual_address != 0;

  auto range_for = [&](uint32_t rva) {
    return pe_file_range(sections, headers_size, file.size(), rva);
  };
  auto add_module = [&](uint32_t rva) {
    if (!rva) return;
    const file_range name = range_for(rva);
    char bytes[512];
    const size_t length = std::min<uint64_t>(name.length, sizeof(bytes));
    if (length && file.read(name.offset, bytes, length) && bytes[0] &&
        memchr(bytes, 0, length)) out->modules.push_back(lower_str(bytes));
  };
  auto directory = [&](size_t index) {
    const auto& dir = dirs[index];
    if (!dir.virtual_address) return file_range{};
    file_range range = range_for(dir.virtual_address);
    if (dir.size) range.length = std::min<uint64_t>(range.length, dir.size);
    return range;
  };

  const file_range imports = directory(TRT_PE_DIR_IMPORT);
  const size_t import_count = std::min<uint64_t>(512,
      imports.length / sizeof(trt_import_descriptor));
  for (size_t i = 0; i < import_count; ++i) {
    trt_import_descriptor desc{};
    if (!file.read(imports.offset + i * sizeof(desc), &desc, sizeof(desc))) return false;
    if (!desc.name && !desc.original_first_thunk && !desc.first_thunk) break;
    add_module(desc.name);
  }
  std::sort(out->modules.begin(), out->modules.end());
  out->modules.erase(std::unique(out->modules.begin(), out->modules.end()),
                     out->modules.end());
  out->startup_modules = out->modules;

  const file_range delays = directory(TRT_PE_DIR_DELAY_IMPORT);
  const size_t delay_count = std::min<uint64_t>(256,
      delays.length / sizeof(trt_delayload_descriptor));
  for (size_t i = 0; i < delay_count; ++i) {
    trt_delayload_descriptor desc{};
    if (!file.read(delays.offset + i * sizeof(desc), &desc, sizeof(desc))) return false;
    if (!desc.name_rva && !desc.iat_rva && !desc.int_rva) break;
    if (desc.attributes & 1) {
      add_module(desc.name_rva);
    } else if (desc.name_rva && static_cast<uint64_t>(desc.name_rva) > image_base) {
      const uint64_t rva = static_cast<uint64_t>(desc.name_rva) - image_base;
      if (rva <= 0xffffffffull) add_module(static_cast<uint32_t>(rva));
    }
  }

  std::sort(out->modules.begin(), out->modules.end());
  out->modules.erase(std::unique(out->modules.begin(), out->modules.end()),
                     out->modules.end());
  out->ok = true;
  return true;
}

// ---------------------------------------------------------------------------
// Engine byte signatures. A binary that delay-loads its engine, or whose
// import names were stripped, still carries the engine's own strings. Only
// unambiguous markers are used (an asset path scheme, a build tag, a product
// name), never a bare "engine" word that would match half the industry.
// ---------------------------------------------------------------------------
struct pe_signatures {
  bool unreal = false;
  bool unity = false;
  bool godot = false;
  bool gamemaker = false;
  bool source = false;
  bool xna = false;
  bool cryengine = false;
  bool re_engine = false;
  bool idtech = false;
  bool decima = false;
  bool defold = false;
  bool cocos = false;
  bool love2d = false;
  bool adobe_air = false;
};

bool contains_bytes(const u8* d, size_t total, const char* needle) {
  const size_t nlen = strlen(needle);
  if (!nlen || total < nlen) return false;
  const u8* p = d;
  const u8* end = d + total - nlen + 1;
  const unsigned char first = (unsigned char)needle[0];
  while (p < end) {
    const void* hit = memchr(p, first, (size_t)(end - p));
    if (!hit) return false;
    const u8* h = (const u8*)hit;
    if (memcmp(h, needle, nlen) == 0) return true;
    p = h + 1;
  }
  return false;
}

// Bounded scan: the head and tail of a huge exe carry the build tags and
// asset paths; the middle of a 500 MB recompile adds minutes for no evidence.
bool scan_signatures(const std::string& path, pe_signatures* out) {
  static const char* const kUnreal[] = {"++UE4+Release", "++UE5+Release",
                                        "/Script/Engine", ".uasset", ".umap"};
  static const char* const kUnity[] = {"UnityPlayer.dll", "Unity IL2CPP",
                                       "Assembly-CSharp.dll"};
  static const char* const kGodot[] = {"GodotEngine", "GodotSharp"};
  static const char* const kGm[] = {"YoYo Games", "data.win"};
  static const char* const kSource[] = {"Source Engine", "vstdlib.dll"};
  static const char* const kXna[] = {"XNA Framework", "Microsoft.Xna.Framework"};
  static const char* const kCry[] = {"CrySystem", "CryEngine", "CryRender"};
  static const char* const kRe[] = {"REEngine", "re_chunk", "re2_", "re7."};
  static const char* const kId[] = {"idRenderSystem", "idDeclManager", "idtech"};
  static const char* const kDecima[] = {"Decima", "Core::Platform::"};
  static const char* const kDefold[] = {"dmengine", "defold", "game.projectc"};
  static const char* const kCocos[] = {"cocos2d", "libcocos"};
  static const char* const kLove[] = {"love2d", "game.love", "lua51.dll"};
  static const char* const kAir[] = {"Adobe AIR", "Adobe Systems Incorporated", "Flash.ocx", "FlashPlayer"};

  scan_file file(path);
  if (!file.size()) return false;
  constexpr uint64_t head_limit = 64u << 20;
  constexpr uint64_t tail_limit = 16u << 20;
  constexpr size_t chunk_size = 1u << 20;
  // Overlap adjacent reads so a marker split across chunks is still visible.
  constexpr size_t overlap = 64;
  std::vector<u8> buffer(chunk_size + overlap);
  auto scan_range = [&](uint64_t start, uint64_t end) {
    for (uint64_t offset = start; offset < end; offset += chunk_size) {
      const size_t length = std::min<uint64_t>(end - offset, buffer.size());
      if (!file.read(offset, buffer.data(), length)) return false;
      auto any = [&](const auto& markers) {
        for (const char* marker : markers) {
          if (contains_bytes(buffer.data(), length, marker)) return true;
        }
        return false;
      };
      out->unreal = out->unreal || any(kUnreal);
      out->unity = out->unity || any(kUnity);
      out->godot = out->godot || any(kGodot);
      out->gamemaker = out->gamemaker || any(kGm);
      out->source = out->source || any(kSource);
      out->xna = out->xna || any(kXna);
      out->cryengine = out->cryengine || any(kCry);
      out->re_engine = out->re_engine || any(kRe);
      out->idtech = out->idtech || any(kId);
      out->decima = out->decima || any(kDecima);
      out->defold = out->defold || any(kDefold);
      out->cocos = out->cocos || any(kCocos);
      out->love2d = out->love2d || any(kLove);
      out->adobe_air = out->adobe_air || any(kAir);
    }
    return true;
  };

  const uint64_t head_end = std::min(file.size(), head_limit);
  if (!scan_range(0, head_end)) return false;
  if (file.size() > head_end) {
    const uint64_t tail_start = file.size() - std::min(file.size(), tail_limit);
    if (!scan_range(std::max(head_end - overlap, tail_start), file.size()))
      return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// Directory walk
// ---------------------------------------------------------------------------
struct exe_candidate {
  std::string rel_path;
  std::string full_path;
  uint64_t size = 0;
  int depth = 0;
  int score = 0;
};

void scan_dir_recursive(const std::string& base_dir, const std::string& rel_dir,
                        int depth, int max_depth,
                        std::vector<exe_candidate>* out_exes,
                        std::vector<std::string>* out_all_files) {
  if (depth > max_depth) return;
  std::string cur_full = rel_dir.empty() ? base_dir : path_join(base_dir, rel_dir);

#ifdef _WIN32
  WIN32_FIND_DATAA fd;
  HANDLE h = FindFirstFileA(path_join(cur_full, "*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return;
  do {
    std::string fn = fd.cFileName;
    if (fn == "." || fn == ".." || fn == "__MACOSX") continue;
    std::string child_rel = rel_dir.empty() ? fn : path_join(rel_dir, fn);
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      std::string fn_low = lower_str(fn);
      if (fn_low != "thirdparty" && fn_low != "prereqs" && fn_low != "extras") {
        scan_dir_recursive(base_dir, child_rel, depth + 1, max_depth,
                           out_exes, out_all_files);
      }
    } else {
      if (out_all_files) out_all_files->push_back(child_rel);
      std::string fn_low = lower_str(fn);
      if (fn_low.size() >= 4 && fn_low.substr(fn_low.size() - 4) == ".exe") {
        if (out_exes && !is_junk_executable(fn)) {
          exe_candidate cand;
          cand.rel_path = child_rel;
          cand.full_path = path_join(base_dir, child_rel);
          cand.size = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
          cand.depth = depth;
          out_exes->push_back(cand);
        }
      }
    }
  } while (FindNextFileA(h, &fd));
  FindClose(h);
#else
  DIR* d = opendir(cur_full.c_str());
  if (!d) return;
  struct dirent* de;
  while ((de = readdir(d)) != nullptr) {
    std::string fn = de->d_name;
    if (fn == "." || fn == ".." || fn == "__MACOSX") continue;
    std::string child_rel = rel_dir.empty() ? fn : path_join(rel_dir, fn);
    std::string child_full = path_join(base_dir, child_rel);

    struct stat st;
    if (stat(child_full.c_str(), &st) != 0) continue;

    if (S_ISDIR(st.st_mode)) {
      std::string fn_low = lower_str(fn);
      if (fn_low != "thirdparty" && fn_low != "prereqs" && fn_low != "extras") {
        scan_dir_recursive(base_dir, child_rel, depth + 1, max_depth,
                           out_exes, out_all_files);
      }
    } else if (S_ISREG(st.st_mode)) {
      if (out_all_files) out_all_files->push_back(child_rel);
      std::string fn_low = lower_str(fn);
      if (fn_low.size() >= 4 && fn_low.substr(fn_low.size() - 4) == ".exe") {
        if (out_exes && !is_junk_executable(fn)) {
          exe_candidate cand;
          cand.rel_path = child_rel;
          cand.full_path = child_full;
          cand.size = (uint64_t)st.st_size;
          cand.depth = depth;
          out_exes->push_back(cand);
        }
      }
    }
  }
  closedir(d);
#endif
}

std::string parent_directory(const std::string& path) {
  const auto separator = path.find_last_of("/\\");
  return separator == std::string::npos ? std::string() : path.substr(0, separator);
}

struct launch_imports {
  std::vector<std::string> all, startup;
  std::vector<trt_import_dependency> dependencies;
  size_t edges_omitted = 0;
};

launch_imports collect_launch_imports(const std::string& game_dir,
                                      const std::string& executable,
                                      const pe_scan& main,
                                      const std::vector<std::string>& files,
                                      const std::string& mounted_directory,
                                      bool disc_image,
                                      const char* disc_exe_dir) {
  const auto exe_dir = lower_str(parent_directory(executable));
  struct dll_path {
    std::string relative;
    std::string physical;
  };
  std::unordered_map<std::string, dll_path> dll_paths;
  for (const auto& file : files) {
    if (!ends_with_ci(file, ".dll")) continue;
    const auto dir = lower_str(parent_directory(file));
    if (disc_image || (!dir.empty() && (dir != exe_dir || !mounted_directory.empty())))
      continue;
    auto [existing, added] = dll_paths.try_emplace(lower_str(file),
                                                   dll_path{file, path_join(game_dir, file)});
    if (!added && file < existing->second.relative)
      existing->second = {file, path_join(game_dir, file)};
  }
  const auto add_mounted_siblings = [&](const std::string& directory) {
    std::vector<std::string> siblings;
    scan_dir_recursive(directory, {}, 0, 0, nullptr, &siblings);
    std::sort(siblings.rbegin(), siblings.rend());
    for (const auto& file : siblings) {
      if (!ends_with_ci(file, ".dll")) continue;
      const auto relative = path_join(parent_directory(executable), file);
      dll_paths.insert_or_assign(lower_str(relative),
                                 dll_path{relative, path_join(directory, file)});
    }
  };
  if (disc_exe_dir && disc_exe_dir[0] && mounted_directory != disc_exe_dir)
    add_mounted_siblings(disc_exe_dir);
  if (!mounted_directory.empty()) add_mounted_siblings(mounted_directory);

  launch_imports result;
  std::unordered_set<std::string> modules, startup_modules;
  std::unordered_map<std::string, trt_import_probe> scanned_files;
  using pending_imports = std::pair<std::vector<std::string>, std::string>;
  std::deque<pending_imports> startup, deferred;
  const auto enqueue = [&](pe_scan image, const std::string& requester, bool required) {
    if (!required) {
      deferred.emplace_back(std::move(image.modules), requester);
      return;
    }
    std::vector<std::string> delay;
    std::set_difference(image.modules.begin(), image.modules.end(),
                        image.startup_modules.begin(), image.startup_modules.end(),
                        std::back_inserter(delay));
    if (!delay.empty()) deferred.emplace_back(std::move(delay), requester);
    startup.emplace_back(std::move(image.startup_modules), requester);
  };
  enqueue(main, executable, true);
  size_t remaining = 64;
  constexpr size_t kMaxReportedEdges = 256;
  // Exhaust the ordinary import graph first. Every edge from a delayed DLL
  // is optional, even if the child import is ordinary within that DLL.
  while (!startup.empty() || !deferred.empty()) {
    const bool required = !startup.empty();
    auto& queue = required ? startup : deferred;
    auto [imports, requester] = std::move(queue.front());
    queue.pop_front();
    const auto importer_dir = lower_str(parent_directory(requester));
    for (const auto& module : imports) {
      modules.insert(module);
      if (required) startup_modules.insert(module);

      trt_import_dependency edge{requester, module, {}, required,
                                  trt_import_probe::runtime_resolution};
      // These names require the actual loader's path or bridge policy.
      if (module.find_first_of("/\\:") == std::string::npos &&
          module != "steam_api.dll" && module != "steam_api64.dll") {
        auto candidate = dll_paths.find(path_join(importer_dir, module));
        if (candidate == dll_paths.end()) candidate = dll_paths.find(path_join(exe_dir, module));
        if (candidate == dll_paths.end()) candidate = dll_paths.find(module);
        if (candidate != dll_paths.end()) {
          edge.candidate = candidate->second.relative;
          const auto seen = scanned_files.find(edge.candidate);
          if (seen != scanned_files.end()) {
            edge.probe = seen->second;
          } else if (!remaining) {
            edge.probe = trt_import_probe::scan_limit;
          } else {
            --remaining;
            pe_scan dependency;
            if (!scan_pe_file(candidate->second.physical, &dependency)) {
              edge.probe = trt_import_probe::invalid_image;
            } else if (dependency.machine != main.machine ||
                       dependency.is_pe32 != main.is_pe32) {
              edge.probe = trt_import_probe::wrong_architecture;
            } else {
              edge.probe = trt_import_probe::bundled;
              enqueue(std::move(dependency), edge.candidate, required);
            }
            scanned_files.emplace(edge.candidate, edge.probe);
          }
        }
      }
      if (result.dependencies.size() < kMaxReportedEdges)
        result.dependencies.push_back(std::move(edge));
      else
        ++result.edges_omitted;
    }
  }
  result.all.assign(modules.begin(), modules.end());
  result.startup.assign(startup_modules.begin(), startup_modules.end());
  std::sort(result.all.begin(), result.all.end());
  std::sort(result.startup.begin(), result.startup.end());
  return result;
}

} // namespace

extern "C" {

const char* trt_engine_type_name(trt_engine_type t) {
  switch (t) {
    case TRT_ENGINE_UNITY_IL2CPP: return "Unity (IL2CPP)";
    case TRT_ENGINE_UNITY_MONO: return "Unity (Mono)";
    case TRT_ENGINE_UNREAL: return "Unreal Engine";
    case TRT_ENGINE_GODOT: return "Godot Engine";
    case TRT_ENGINE_GAMEMAKER: return "GameMaker";
    case TRT_ENGINE_FNA_XNA: return "FNA / XNA (Mono Host)";
    case TRT_ENGINE_SOURCE: return "Source Engine";
    case TRT_ENGINE_CUSTOM_NATIVE: return "Custom Native C/C++";
    case TRT_ENGINE_MANAGED_DOTNET: return "Managed (.NET / Mono Host)";
    case TRT_ENGINE_UNIVERSAL: return "Universal (One Engine For Everything)";
    case TRT_ENGINE_ADOBE_AIR: return "Adobe AIR / Flash Captive Runtime";
    default: return "Unknown Engine";
}

  }
const char* trt_graphics_api_name(trt_graphics_api g) {
  switch (g) {
    case TRT_GFX_D3D11: return "Direct3D 11 (Passthrough)";
    case TRT_GFX_D3D12: return "Direct3D 12 (Recording/Submit)";
    case TRT_GFX_D3D9: return "Direct3D 9 (d3d9to11 Bridge)";
    case TRT_GFX_VULKAN: return "Vulkan (Tiramisu ICD)";
    case TRT_GFX_OPENGL: return "OpenGL (WGL Bridge)";
    default: return "Auto / Default";
}

  }
const char* trt_audio_middleware_name(trt_audio_middleware a) {
  switch (a) {
    case TRT_AUDIO_FMOD: return "FMOD Studio / LowLevel";
    case TRT_AUDIO_XAUDIO2: return "XAudio2";
    case TRT_AUDIO_WASAPI: return "WASAPI Core";
    case TRT_AUDIO_OPENAL: return "OpenAL Soft";
    case TRT_AUDIO_WWISE: return "Wwise (AkSoundEngine)";
    default: return "DirectSound / System";
}

  }
uint32_t trt_steam_read_appid(const char* game_dir) {
  if (!game_dir || !game_dir[0]) return 0;
  std::ifstream file(path_join(game_dir, "steam_appid.txt"), std::ios::binary);
  char bytes[64];
  file.read(bytes, sizeof(bytes));
  if (!file.eof() || file.bad()) return 0;
  const auto length = static_cast<size_t>(file.gcount());
  size_t start = 0;
  size_t end = length;
  while (start < end && std::isspace(static_cast<unsigned char>(bytes[start]))) ++start;
  while (end > start && std::isspace(static_cast<unsigned char>(bytes[end - 1]))) --end;
  if (end == start || end - start > 10) return 0;
  uint64_t value = 0;
  while (start < end) {
    const char digit = bytes[start++];
    if (digit < '0' || digit > '9') return 0;
    value = value * 10 + static_cast<unsigned>(digit - '0');
  }

  // Older releases wrote Spacewar's AppID for unrelated games. A legacy
  // sidecar alone cannot distinguish that placeholder from a real install.
  constexpr uint32_t kLegacyPlaceholderAppId = 480;
  if (value == kLegacyPlaceholderAppId || value > UINT32_MAX) return 0;
  return static_cast<uint32_t>(value);
}

int trt_pe_scan_import_modules(const char* path, char* out_csv, size_t cap) {
  if (out_csv && cap) out_csv[0] = 0;
  if (!path || !path[0]) return -1;
  pe_scan scan;
  if (!scan_pe_file(path, &scan)) return -1;
  if (out_csv && cap) {
    size_t used = 0;
    for (size_t i = 0; i < scan.modules.size(); ++i) {
      const std::string& m = scan.modules[i];
      const size_t need = m.size() + (i ? 1 : 0) + 1;
      if (used + need > cap) break;
      if (i) out_csv[used++] = ',';
      memcpy(out_csv + used, m.data(), m.size());
      used += m.size();
      out_csv[used] = 0;
    }
  }
  return (int)scan.modules.size();
}

static bool select_guest_executable(const std::string& base_dir,
                                    const std::string& game_name,
                                    const std::string& hint, bool exact,
                                    std::vector<std::string>* all_files,
                                    exe_candidate* chosen, pe_scan* scan,
                                    std::string* rejected) {
  const std::string hint_lower = lower_str(hint);

  // Directory launches search the bundle for candidates. An exact file
  // only needs its sibling DLLs and the engine payload checks below.
  std::vector<exe_candidate> exes;
  scan_dir_recursive(base_dir, "", 0, exact ? 0 : 5, &exes, all_files);

  // If a target executable hint was provided, ensure it is considered even if
  // directory recursion missed it or truncated early.
  if (!hint.empty() && file_exists(path_join(base_dir, hint))) {
    const auto found = std::find_if(exes.begin(), exes.end(), [&](const exe_candidate& c) {
      return lower_str(c.rel_path) == hint_lower;
    });
    if (found == exes.end()) {
      exe_candidate cand{};
      cand.rel_path = hint;
      cand.full_path = path_join(base_dir, hint);
      cand.size = static_cast<size_t>(scan_file(cand.full_path).size());
      exes.push_back(cand);
    }
  }

  // 2. Score executable candidates to identify the true primary binary
  std::string g_low = lower_str(game_name);
  for (auto& cand : exes) {
    cand.score = 100;
    std::string fn = cand.rel_path;
    size_t s_pos = fn.find_last_of("/\\");
    if (s_pos != std::string::npos) fn = fn.substr(s_pos + 1);
    std::string stem_low = lower_str(fn);
    if (stem_low.size() >= 4 && stem_low.substr(stem_low.size() - 4) == ".exe") {
      stem_low = stem_low.substr(0, stem_low.size() - 4);
    }
    std::string rel_low = lower_str(cand.rel_path);
    std::string rel_norm = rel_low;
    std::replace(rel_norm.begin(), rel_norm.end(), '\\', '/');

    // Exact name match or shipping name match
    if (!g_low.empty()) {
      if (stem_low == g_low) cand.score += 300;
      if (stem_low == g_low + "-win64-shipping") cand.score += 350;
      if (stem_low.find(g_low) != std::string::npos) cand.score += 150;
    }
    // Unreal/UE5 shipping exe detection: Binaries/Win64/<Game>-Win64-Shipping.exe
    // (or Win32). The real binary lives three levels down and owns the payload;
    // a root-level bootstrapper must never win by depth alone.
    if (is_unreal_shipping_stem(stem_low)) {
      cand.score += 300;
      if (rel_norm.find("binaries/win64/") != std::string::npos ||
          rel_norm.find("binaries/win32/") != std::string::npos) {
        cand.score += 300;
      }
    }
    if (is_unreal_launcher_stem(stem_low)) cand.score -= 600;
    if (stem_low == "gmod" && (rel_norm.find("bin/win64/") != std::string::npos)) {
      cand.score += 200;
    }
    if (stem_low == "factorio" && (rel_norm.find("bin/x64/") != std::string::npos)) {
      cand.score += 200;
    }

    // Prefer root or 1-level deep binaries
    if (cand.depth == 0) cand.score += 80;
    else if (cand.depth == 1) cand.score += 40;
    else cand.score -= cand.depth * 25;

    // Prefer substantial file sizes
    if (cand.size > 20000000) cand.score += 60; // > 20MB
    else if (cand.size > 2000000) cand.score += 30; // > 2MB
    else if (cand.size < 100000) cand.score -= 50; // tiny helper stub

  }
  std::sort(exes.begin(), exes.end(), [&](const exe_candidate& a, const exe_candidate& b) {
    const bool a_hint = !hint.empty() && lower_str(a.rel_path) == hint_lower;
    const bool b_hint = !hint.empty() && lower_str(b.rel_path) == hint_lower;
    if (a_hint != b_hint) return a_hint;
    if (a_hint && (a.rel_path == hint) != (b.rel_path == hint))
      return a.rel_path == hint;
    if (a.score != b.score) return a.score > b.score;
    return a.rel_path < b.rel_path;
  });

  // 3. Inspect candidates in score order until one is a readable PE. A
  // launcher, an uninstaller, or a truncated copy at the top of the ranking
  // must not hide the real game binary behind it, and an exe that is not a PE
  // at all is refused by name instead of being guessed as PE64 (that guess
  // used to reach the loader as a wrong-arch launch).
  for (const auto& cand : exes) {
    if (exact && cand.rel_path != hint) continue;
    pe_scan s;
    if (scan_pe_file(cand.full_path, &s) && s.is_guest_exe) {
      *chosen = cand;
      *scan = std::move(s);
      return true;
    }
    if (rejected) *rejected += (rejected->empty() ? "" : ", ") + cand.rel_path;
  }
  return false;
}

bool trt_find_guest_executable(const char* game_dir, const char* relative_exe,
                               std::string* selected) {
  if (!game_dir || !game_dir[0] || !selected) return false;
  selected->clear();
  const std::string base = game_dir;
  const auto last = base.find_last_of("/\\");
  const auto game_name = last == std::string::npos ? base : base.substr(last + 1);
  const std::string hint = normalize_exe_hint(relative_exe ? relative_exe : "");
  if (relative_exe && (hint.empty() || !ends_with_ci(hint, ".exe"))) return false;
  if (!hint.empty()) {
    pe_scan scan;
    if (!scan_pe_file(path_join(base, hint), &scan) || !scan.is_guest_exe) return false;
    *selected = hint;
    return true;
  }
  exe_candidate chosen;
  pe_scan scan;
  if (!select_guest_executable(base, game_name, {}, false, nullptr, &chosen,
                               &scan, nullptr)) return false;
  *selected = chosen.rel_path;
  return true;
}

static bool synthesize_engine(const char* game_dir, const char* target_exe_hint,
                              trt_engine_profile* out_profile, bool exact,
                              const trt_mounted_launch* mounted = nullptr) {
  if (!game_dir || !game_dir[0] || !out_profile) return false;
  *out_profile = {};

  std::string base_dir = game_dir;
  // Clean trailing separator
  while (base_dir.size() > 1 && (base_dir.back() == '/' || base_dir.back() == '\\')) {
    base_dir.pop_back();

  // Extract base game name
  }
  std::string game_name;
  size_t last_slash = base_dir.find_last_of("/\\");
  if (last_slash != std::string::npos) {
    game_name = base_dir.substr(last_slash + 1);
  } else {
    game_name = base_dir;

  }
  if (mounted && mounted->title && mounted->title[0]) game_name = mounted->title;
  out_profile->game_name = game_name;
  out_profile->game_dir = base_dir;
  if (mounted && mounted->report_dir) out_profile->report_dir = mounted->report_dir;

  const std::string hint = normalize_exe_hint(target_exe_hint ? target_exe_hint : "");
  std::vector<std::string> all_files;
  pe_scan scan;
  exe_candidate chosen;
  std::string rejected;
  const bool override_exe = mounted && mounted->mounted_exe && mounted->mounted_exe[0];
  bool selected;
  if (override_exe) {
    chosen.rel_path = hint;
    chosen.full_path = mounted->mounted_exe;
    selected = !hint.empty() && scan_pe_file(chosen.full_path, &scan) && scan.is_guest_exe;
    if (selected) scan_dir_recursive(base_dir, "", 0, mounted->disc_image ? 0 : 5,
                                    nullptr, &all_files);
  } else {
    selected = select_guest_executable(base_dir, game_name, hint, exact, &all_files,
                                       &chosen, &scan, &rejected);
  }
  if (!selected) {
    char line[900];
    if (rejected.empty())
      snprintf(line, sizeof(line),
               "synthesizer: REFUSED %s - no executable found to synthesize",
               game_name.c_str());
    else
      snprintf(line, sizeof(line),
               "synthesizer: REFUSED %s - no supported x86/x64 PE executable (%s); "
               "architecture is never guessed",
               game_name.c_str(), rejected.c_str());
    trt_core_log(line);
    return false;
  }
  out_profile->main_exe_rel = chosen.rel_path;
  if (mounted && mounted->disc_image && mounted->relative_exe)
    out_profile->main_exe_rel = normalize_exe_hint(mounted->relative_exe);
  out_profile->main_exe_abs = chosen.full_path;
  out_profile->pe_scanned = true;
  out_profile->is_pe32 = scan.is_pe32;
  out_profile->is_pe64 = scan.is_pe64;
  out_profile->is_managed = scan.is_managed;
  // An explicit launch hint can select an executable outside the bounded
  // discovery walk. Inventory its directory too, without opening up a second
  // recursive search, so the import scan sees the DLLs the loader can use.
  if (std::find(all_files.begin(), all_files.end(), chosen.rel_path) ==
      all_files.end()) {
    const auto launch_dir = parent_directory(chosen.rel_path);
    if (!launch_dir.empty()) {
      std::vector<exe_candidate> ignored;
      scan_dir_recursive(base_dir, launch_dir, 0, 0, &ignored, &all_files);
    }
  }
  // UE payload closure scans the real Content/Paks tree (three levels down),
  // not just the executable's folder. Computed once and reused by engine
  // classification and by the payload check below.
  const unreal_payload_scan unreal_payload =
      scan_unreal_payload(base_dir, chosen.rel_path);
  auto imports = collect_launch_imports(base_dir, chosen.rel_path, scan, all_files,
      override_exe ? parent_directory(chosen.full_path) : std::string{},
      mounted && mounted->disc_image, mounted ? mounted->disc_exe_dir : nullptr);
  out_profile->imported_modules = std::move(imports.all);
  out_profile->startup_modules = std::move(imports.startup);
  out_profile->dependencies = std::move(imports.dependencies);
  out_profile->dependency_edges_omitted = imports.edges_omitted;
  out_profile->import_roles_scanned = true;
  // Verdict detection markers: anti-cheat helpers/drivers and protector
  // binaries in the folder, protector sections on the main exe. Capped so
  // profile.json stays small; presence is the signal, not the full list.
  for (const auto& f : all_files) {
    const std::string rel_lower = lower_str(f);
    if (out_profile->anti_cheat_files.size() < 8 &&
        anti_cheat_file_lower(rel_lower))
      out_profile->anti_cheat_files.push_back(f);
    if (out_profile->copy_protection_markers.size() < 8 &&
        copy_protection_file_lower(rel_lower))
      out_profile->copy_protection_markers.push_back(f);
  }
  for (const auto& section : scan.section_names) {
    if (out_profile->copy_protection_markers.size() < 8 &&
        copy_protection_section_lower(section))
      out_profile->copy_protection_markers.push_back("section " + section);
  }
  auto mod_is = [&](const char* name) {
    const std::string want = lower_str(name);
    return std::binary_search(out_profile->imported_modules.begin(),
                              out_profile->imported_modules.end(), want);
  };
  auto mod_prefix = [&](const char* prefix) {
    const std::string p = lower_str(prefix);
    for (const auto& m : out_profile->imported_modules) {
      if (m.compare(0, p.size(), p) == 0) return true;
    }
    return false;
  };
  auto file_suffix = [&](const char* suffix) {
    const std::string s = lower_str(suffix);
    for (const auto& f : all_files) {
      if (f.size() >= s.size() &&
          std::equal(s.rbegin(), s.rend(), f.rbegin(),
                     [](char lhs, char rhs) { return lhs == lower_char(rhs); })) {
        return true;
      }
    }
    return false;
  };

  // 3b. Read executable name, stem, and Steam identity early so title profiles
  // can guide classification, graphics backends, and command line synthesis.
  const size_t exe_sl2 = chosen.rel_path.find_last_of("/\\");
  std::string exe_fn = (exe_sl2 == std::string::npos)
                           ? chosen.rel_path
                           : chosen.rel_path.substr(exe_sl2 + 1);
  std::string stem = exe_fn;
  if (ends_with_ci(stem, ".exe")) stem = stem.substr(0, stem.size() - 4);
  const std::string stem_lower = lower_str(stem);

  const bool has_steam_api = mod_is("steam_api64.dll") || mod_is("steam_api.dll") ||
                             file_suffix("steam_api64.dll") || file_suffix("steam_api.dll");
  const bool has_steam_client = mod_is("steamclient64.dll") ||
                                file_suffix("steamclient64.dll");
  out_profile->has_steam = has_steam_api || has_steam_client;
  out_profile->steam_appid = mounted ? mounted->steam_appid : trt_steam_read_appid(base_dir.c_str());
  const uint32_t aid = out_profile->steam_appid;

  // 4. Engine classification - imports first, disk contents second.
  const bool is_managed = out_profile->is_managed;
  // Universal mode: no engine evidence + no is_managed -> TRT_ENGINE_UNIVERSAL.
  // PC games are also universal-first (the universal guest is the "one engine
  // for everything"): classify every unmanaged, no-evidence game as universal
  // unless a higher-evidence engine is found below.
  const bool no_engine_evidence = !is_managed &&
      out_profile->engine_type == TRT_ENGINE_UNKNOWN;
  const bool imp_unity_player = mod_is("unityplayer.dll");
  const bool imp_il2cpp = mod_is("gameassembly.dll");
  const bool imp_mono = mod_prefix("mono-2.0") || mod_is("mono.dll");
  const bool imp_fna = mod_is("fna.dll");
  const bool imp_monogame = mod_prefix("monogame.framework");
  const bool imp_xna = mod_prefix("microsoft.xna.framework");

  pe_signatures sig;
  const bool have_sig = scan_signatures(chosen.full_path, &sig);

  const bool disk_unity_player = file_suffix("unityplayer.dll");
  const bool disk_il2cpp = file_suffix("gameassembly.dll");
  const bool disk_mono =
      file_suffix("mono-2.0.dll") || file_suffix("assembly-csharp.dll") ||
      file_suffix("monobleedingedge.dll");
  const bool disk_fna = file_suffix("fna.dll") || file_suffix("monogame.framework.dll");

  const bool is_unity_il2cpp = imp_il2cpp || disk_il2cpp;
  const bool is_unity_mono =
      imp_unity_player || imp_mono || disk_unity_player || disk_mono ||
      (have_sig && sig.unity);
  const bool is_fna = imp_fna || imp_monogame || imp_xna || disk_fna ||
                      (have_sig && sig.xna);

  // Other engines also use .pak archives. Only the real Unreal payload layout
  // (Content/Paks under the install root) supplies engine evidence; a bare
  // top-level .pak on its own does not (see payload closure below).
  const bool unreal_pak_layout = unreal_payload.content_paks_archives;
  const bool is_adobe_air =
      mod_is("adobe air.dll") || mod_is("flash.ocx") ||
      file_suffix("adobe air.dll") || file_suffix("adobe air") ||
      aid == 668210 || aid == 322110 ||
      stem_lower == "sfpa" || stem_lower == "20xx" ||
      (have_sig && sig.adobe_air);

  const bool is_unreal =
      mod_prefix("ue4game") || mod_prefix("ue5game") || mod_prefix("unrealengine") ||
      file_suffix("-shipping.exe") ||
      unreal_pak_layout || file_suffix(".utoc") || file_suffix(".ucas") ||
      aid == 3949040 ||
      (have_sig && sig.unreal);
  // Godot: .pck container, a godot runtime module, or the engine's own strings.
  const bool is_godot = mod_prefix("godot") || file_suffix(".pck") ||
                        file_suffix("godotsharp.dll") || (have_sig && sig.godot);
  // GameMaker: the compiled game is data.win / game.unx; nothing else counts.
  const bool is_gamemaker = file_suffix("data.win") || file_suffix("game.unx") ||
                            file_suffix("game.ios") || (have_sig && sig.gamemaker);
  // Source: VPK containers, the tier0/vstdlib pair, or the engine's banner.
  const bool is_source = mod_is("tier0.dll") || mod_is("vstdlib.dll") ||
                         file_suffix(".vpk") || file_suffix("engine.dll") ||
                         aid == 70 || aid == 220 || aid == 400 || aid == 4000 ||
                         stem_lower == "hl" || stem_lower == "hl2" || stem_lower == "gmod" ||
                         (have_sig && sig.source);

  const bool is_cry = mod_prefix("crysystem") || mod_prefix("cryrender") ||
                      file_suffix("crysystem.dll") || (have_sig && sig.cryengine);
  const bool is_re = (have_sig && sig.re_engine) || file_suffix("re_chunk_000.pak");
  const bool is_id = (have_sig && sig.idtech);
  const bool is_decima = (have_sig && sig.decima) || aid == 2215430 || stem_lower == "ghostoftsushima";
  const bool is_console_port =
      aid == 2215430 || aid == 1817070 ||
      stem_lower == "ghostoftsushima" || stem_lower == "spider-man" ||
      file_suffix("pspcsdk.dll") || file_suffix("pspc_sdk.dll") ||
      mod_is("pspcsdk.dll");
  const bool is_defold = (have_sig && sig.defold) || file_suffix("game.projectc");
  const bool is_cocos = (have_sig && sig.cocos) || mod_prefix("cocos2d") || file_suffix("cocos2d.dll");
  const bool is_love = (have_sig && sig.love2d) || file_suffix("game.love");

  if (is_managed && is_fna) {
    out_profile->engine_type = TRT_ENGINE_FNA_XNA;
  } else if (is_managed && is_unity_mono) {
    out_profile->engine_type = TRT_ENGINE_UNITY_MONO;
  } else if (is_managed) {
    out_profile->engine_type = TRT_ENGINE_MANAGED_DOTNET;
  } else if (is_unity_il2cpp) {
    out_profile->engine_type = TRT_ENGINE_UNITY_IL2CPP;
  } else if (is_unity_mono) {
    out_profile->engine_type = TRT_ENGINE_UNITY_MONO;
  } else if (is_fna) {
    out_profile->engine_type = TRT_ENGINE_FNA_XNA;
  } else if (is_unreal) {
    out_profile->engine_type = TRT_ENGINE_UNREAL;
  } else if (is_godot) {
    out_profile->engine_type = TRT_ENGINE_GODOT;
  } else if (is_gamemaker) {
    out_profile->engine_type = TRT_ENGINE_GAMEMAKER;
  } else if (is_source) {
    out_profile->engine_type = TRT_ENGINE_SOURCE;
  } else if (is_adobe_air) {
    out_profile->engine_type = TRT_ENGINE_ADOBE_AIR;
  } else if (is_cry || is_re || is_id || is_decima || is_console_port || is_defold || is_cocos || is_love) {
    out_profile->engine_type = TRT_ENGINE_CUSTOM_NATIVE;
  } else if (is_managed) {
    // Managed with no engine evidence — already covered above, but keep a
    // defensive fallback for future expansion.
    out_profile->engine_type = TRT_ENGINE_MANAGED_DOTNET;
  } else if (no_engine_evidence) {
    out_profile->engine_type = TRT_ENGINE_UNIVERSAL;
  } else {
    out_profile->engine_type = TRT_ENGINE_CUSTOM_NATIVE;
  }
  if (out_profile->engine_type == TRT_ENGINE_UNIVERSAL) {
    out_profile->universal_flags |= TRT_UNIV_CLEAR_PC;  // PC games: universal-first
  }

  // Prefer renderer imports in the startup graph. Delay-loaded providers
  // remain visible as hints when startup imports make no renderer choice.
  struct renderer_imports {
    bool d12, d11, d9, vulkan, gl;
    bool any() const { return d12 || d11 || d9 || vulkan || gl; }
  };
  auto renderer_for = [](const std::vector<std::string>& modules) {
    auto has = [&](const char* name) {
      return std::binary_search(modules.begin(), modules.end(), name);
    };
    return renderer_imports{has("d3d12.dll"),
        has("d3d11.dll") || has("d3d10_1.dll") || has("d3d10.dll"),
        has("d3d9.dll") || has("d3d8.dll") || has("ddraw.dll"),
        has("vulkan-1.dll"), has("opengl32.dll")};
  };
  const auto startup_renderer = renderer_for(out_profile->startup_modules);
  const auto all_renderers = renderer_for(out_profile->imported_modules);
  out_profile->graphics_from_delay_imports = !startup_renderer.any() && all_renderers.any();
  const auto [imp_d12, imp_d11, imp_d9, imp_vk, imp_gl] =
      startup_renderer.any() ? startup_renderer : all_renderers;

  const bool prefer_d3d11 = out_profile->engine_type == TRT_ENGINE_UNITY_IL2CPP ||
                            out_profile->engine_type == TRT_ENGINE_UNITY_MONO ||
                            out_profile->engine_type == TRT_ENGINE_UNREAL ||
                            out_profile->engine_type == TRT_ENGINE_FNA_XNA;
  const bool is_unity_engine =
      out_profile->engine_type == TRT_ENGINE_UNITY_IL2CPP ||
      out_profile->engine_type == TRT_ENGINE_UNITY_MONO;

  if (out_profile->engine_type == TRT_ENGINE_UNIVERSAL) {
    // Universal guest: prefer a GPU-backed API when the game's imports hint
    // at one (the universal host/guest translates PC imports to Xbox
    // equivalents; this picks the right GPU path to translate into).
    if (imp_d11) out_profile->preferred_gfx = TRT_GFX_D3D11;
    else if (imp_d12) out_profile->preferred_gfx = TRT_GFX_D3D12;
    else if (imp_vk) out_profile->preferred_gfx = TRT_GFX_VULKAN;
    else if (imp_d9) out_profile->preferred_gfx = TRT_GFX_D3D9;
    else if (imp_gl) out_profile->preferred_gfx = TRT_GFX_OPENGL;
  } else if (out_profile->engine_type == TRT_ENGINE_SOURCE) {
    out_profile->preferred_gfx = TRT_GFX_D3D9;
  } else if (aid == 4121170 || lower_str(game_name).find("scratch creek") != std::string::npos) {
    out_profile->preferred_gfx = TRT_GFX_D3D12;
  } else if (aid == 2215430 || aid == 1817070 ||
             stem_lower == "ghostoftsushima" || stem_lower == "spider-man") {
    out_profile->preferred_gfx = TRT_GFX_D3D12;
  } else if (out_profile->engine_type == TRT_ENGINE_ADOBE_AIR) {
    out_profile->preferred_gfx = imp_d9 ? TRT_GFX_D3D9 : TRT_GFX_D3D11;
  } else if (out_profile->engine_type == TRT_ENGINE_GODOT && imp_vk) {
    out_profile->preferred_gfx = TRT_GFX_VULKAN;
  } else if (prefer_d3d11 && imp_d11) {
    out_profile->preferred_gfx = TRT_GFX_D3D11;
  } else if (is_unity_engine && !imp_d12 && !imp_vk) {
    // Unity Mono/IL2CPP builds on Windows load d3d11.dll dynamically even when
    // the bootstrapper statically imports opengl32.dll (e.g. Cuphead.exe).
    out_profile->preferred_gfx = TRT_GFX_D3D11;
  } else if (imp_d12) {
    out_profile->preferred_gfx = TRT_GFX_D3D12;
  } else if (imp_d11) {
    out_profile->preferred_gfx = TRT_GFX_D3D11;
  } else if (imp_vk) {
    out_profile->preferred_gfx = TRT_GFX_VULKAN;
  } else if (imp_d9) {
    out_profile->preferred_gfx = TRT_GFX_D3D9;
  } else if (imp_gl) {
    out_profile->preferred_gfx = TRT_GFX_OPENGL;
  } else {
    out_profile->preferred_gfx = TRT_GFX_D3D11; // bridge default
  }

  // 6. Audio middleware from the real imports.
  const bool imp_fmod = mod_is("fmod.dll") || mod_is("fmod64.dll") ||
                        mod_is("fmodstudio.dll") || mod_is("fmodstudio64.dll") ||
                        mod_prefix("fmod");
  const bool imp_wwise = mod_prefix("aksoundengine") || mod_prefix("akaudio");
  const bool imp_xaudio = mod_prefix("xaudio2") || mod_is("xaudio2.dll");
  const bool imp_openal = mod_is("openal32.dll");

  if (out_profile->engine_type == TRT_ENGINE_SOURCE ||
      out_profile->engine_type == TRT_ENGINE_ADOBE_AIR) {
    out_profile->preferred_audio = TRT_AUDIO_WASAPI;
  } else if (imp_fmod) out_profile->preferred_audio = TRT_AUDIO_FMOD;
  else if (imp_wwise) out_profile->preferred_audio = TRT_AUDIO_WWISE;
  else if (imp_xaudio) out_profile->preferred_audio = TRT_AUDIO_XAUDIO2;
  else if (imp_openal) out_profile->preferred_audio = TRT_AUDIO_OPENAL;
  else out_profile->preferred_audio = TRT_AUDIO_WASAPI;

  // 7. Engine-specific command line (only arguments that engine actually parses).
  //    Screen size is part of it: the console renders into a 1080p-class
  //    compositor inside a 5 GB Dev-Mode budget, so a title left on its
  //    4K/high-VRAM defaults spends that budget on buffers it cannot show.
  //    Apply any per-game TFX internal resolution from data/game-needs.json
  //    first (off by default); TRT_SCREEN still overrides when set.
  {
    trt_game_needs early_needs;
    if (trt_game_needs_lookup_for_app(aid, game_name.c_str(),
                                      out_profile->main_exe_rel.c_str(),
                                      &early_needs)) {
      out_profile->needs_tfx_upscale = early_needs.tfx_upscale;
      out_profile->needs_tfx_mode =
          (early_needs.tfx_mode && early_needs.tfx_mode[0]) ? early_needs.tfx_mode : "auto";
      out_profile->needs_tfx_internal_width = static_cast<int>(early_needs.tfx_internal_width);
      out_profile->needs_tfx_internal_height = static_cast<int>(early_needs.tfx_internal_height);
      if (early_needs.tfx_upscale && early_needs.tfx_internal_width >= 320u &&
          early_needs.tfx_internal_height >= 240u &&
          early_needs.tfx_internal_width <= 3840u &&
          early_needs.tfx_internal_height <= 2160u) {
        out_profile->screen_width = static_cast<int>(early_needs.tfx_internal_width);
        out_profile->screen_height = static_cast<int>(early_needs.tfx_internal_height);
      }
    }
    const char* env_screen = getenv("TRT_SCREEN");
    int sw = 0, sh = 0;
    if (env_screen && sscanf(env_screen, "%dx%d", &sw, &sh) == 2 && sw >= 320 &&
        sh >= 240 && sw <= 3840 && sh <= 2160) {
      out_profile->screen_width = sw;
      out_profile->screen_height = sh;
    }
  }
  const std::string sw = std::to_string(out_profile->screen_width);
  const std::string sh = std::to_string(out_profile->screen_height);
  switch (out_profile->engine_type) {
    case TRT_ENGINE_UNITY_IL2CPP:
    case TRT_ENGINE_UNITY_MONO:
      if (!out_profile->graphics_from_delay_imports) {
        if (out_profile->preferred_gfx == TRT_GFX_D3D12)
          out_profile->cmdline_args.push_back("-force-d3d12");
        else if (out_profile->preferred_gfx == TRT_GFX_D3D11)
          out_profile->cmdline_args.push_back("-force-d3d11");
      }
      out_profile->cmdline_args.push_back("-screen-width");
      out_profile->cmdline_args.push_back(sw);
      out_profile->cmdline_args.push_back("-screen-height");
      out_profile->cmdline_args.push_back(sh);
      out_profile->cmdline_args.push_back("-screen-fullscreen");
      out_profile->cmdline_args.push_back(out_profile->fullscreen ? "1" : "0");
      out_profile->cmdline_args.push_back("-logFile");
      out_profile->cmdline_args.push_back("C:\\Temp\\unity.log");
      break;
    case TRT_ENGINE_UNREAL: {
      out_profile->cmdline_args.push_back("-windowed");
      out_profile->cmdline_args.push_back("-ResX=" + sw);
      out_profile->cmdline_args.push_back("-ResY=" + sh);
      out_profile->cmdline_args.push_back("-NoVerifyGC");
      // -nohmd: no HMD/VR device exists under the compositor.
      // -novsync: frame pacing is owned by the host, not a guest swapchain.
      out_profile->cmdline_args.push_back("-nohmd");
      out_profile->cmdline_args.push_back("-novsync");
      // UE5 defaults to the D3D12 RHI, which is recorded-only here. Unless the
      // project itself pins D3D12, force the D3D11 RHI so frames actually
      // reach the window; this also updates the profile/preflight verdict.
      const bool d3d12_only = unreal_project_requires_d3d12(base_dir, all_files);
      if (d3d12_only) {
        out_profile->preferred_gfx = TRT_GFX_D3D12;
        out_profile->cmdline_args.push_back("-d3d12");
      } else if (out_profile->preferred_gfx == TRT_GFX_VULKAN) {
        out_profile->cmdline_args.push_back("-vulkan");
      } else {
        out_profile->preferred_gfx = TRT_GFX_D3D11;
        out_profile->cmdline_args.push_back("-dx11");
      }
      break;
    }
    case TRT_ENGINE_SOURCE: {
      out_profile->default_input_mode = "pad2kbm";
      if (aid == 70 || stem_lower == "hl") {
        out_profile->cmdline_args.push_back("-game");
        out_profile->cmdline_args.push_back("valve");
        out_profile->cmdline_args.push_back("-soft");
        out_profile->cmdline_args.push_back("-condebug");
        out_profile->cmdline_args.push_back("-novid");
        out_profile->cmdline_args.push_back("-w");
        out_profile->cmdline_args.push_back(sw);
        out_profile->cmdline_args.push_back("-h");
        out_profile->cmdline_args.push_back(sh);
      } else if (aid == 220 || (stem_lower == "hl2" && dir_exists(path_join(base_dir, "hl2")))) {
        out_profile->cmdline_args.push_back("-game");
        out_profile->cmdline_args.push_back("hl2");
        out_profile->cmdline_args.push_back("-condebug");
        out_profile->cmdline_args.push_back("-novid");
      } else if (aid == 400 || (stem_lower == "hl2" && dir_exists(path_join(base_dir, "portal")))) {
        out_profile->cmdline_args.push_back("-game");
        out_profile->cmdline_args.push_back("portal");
        out_profile->cmdline_args.push_back("-condebug");
        out_profile->cmdline_args.push_back("-novid");
      } else if (aid == 4000 || stem_lower == "gmod") {
        out_profile->cmdline_args.push_back("-condebug");
        out_profile->cmdline_args.push_back("--single-process");
        out_profile->cmdline_args.push_back("--no-sandbox");
      } else {
        static const char* const kSourceMods[] = {
            "cstrike", "tf", "left4dead", "left4dead2", "portal2", "dod", "dods", "bms", "hl1"
        };
        std::string found_mod;
        for (const char* m : kSourceMods) {
          if (dir_exists(path_join(base_dir, m))) {
            found_mod = m;
            break;
          }
        }
        if (!found_mod.empty()) {
          out_profile->cmdline_args.push_back("-game");
          out_profile->cmdline_args.push_back(found_mod);
        }
        out_profile->cmdline_args.push_back("-condebug");
        out_profile->cmdline_args.push_back("-novid");
      }
      break;
    }
    case TRT_ENGINE_ADOBE_AIR:
      out_profile->default_input_mode = "controller";
      break;
    case TRT_ENGINE_CUSTOM_NATIVE:
    case TRT_ENGINE_UNIVERSAL: {
      if (is_console_port) {
        out_profile->cmdline_args.push_back("-nolauncher");
      }
      break;
    }
    default:
      break;
  }

  // 8. Configuration environment
  // TRT_SYNTH_DRY_RUN permits classification without writing a profile.
  const bool dry_run = getenv("TRT_SYNTH_DRY_RUN") != nullptr;

  // 8b. Payload closure: step 4 classified the exe; this proves the engine
  //     data it loads next is actually here. An exe copied without its engine
  //     payload still classifies as Unity/UE and then dies in its own loader
  //     ("Failed to load mono"), so every missing piece is named now.
  {
    const size_t parent_end = chosen.full_path.find_last_of("/\\");
    const std::string exe_dir = parent_end == std::string::npos
                                    ? base_dir : chosen.full_path.substr(0, parent_end);
    auto find_dir = [](const std::vector<std::string>& children,
                       const std::string& want) {
      for (const auto& k : children) {
        if (lower_str(k) == lower_str(want)) return k;
      }
      return std::string();
    };
    auto add_missing = [&](const std::string& what) {
      out_profile->missing_payload.push_back(what);
    };

    if (out_profile->engine_type == TRT_ENGINE_UNITY_IL2CPP ||
        out_profile->engine_type == TRT_ENGINE_UNITY_MONO) {
      const auto exe_children = list_child_dirs(exe_dir);
      const std::string data = find_dir(exe_children, stem + "_Data");
      if (data.empty()) {
        add_missing(stem + "_Data (Unity engine data: scenes, assets, managed code)");
      } else {
        const std::string data_dir = path_join(exe_dir, data);
        const std::vector<std::string> data_kids = list_child_dirs(data_dir);
        auto data_has = [&](const std::string& want) {
          for (const auto& k : data_kids)
            if (lower_str(k) == lower_str(want)) return true;
          return false;
        };
        if (out_profile->is_managed ||
            out_profile->engine_type == TRT_ENGINE_UNITY_MONO) {
          const bool managed = data_has("Managed");
          const bool embedded_mono = data_has("Mono");
          const bool bleeding =
              !find_dir(exe_children, "MonoBleedingEdge").empty() || data_has("MonoBleedingEdge");
          if (!managed && !embedded_mono && !bleeding) {
            add_missing(data + "/Managed (scripts) or " + data +
                        "/Mono/EmbedRuntime (runtime)");
          }
        }
        if (out_profile->engine_type == TRT_ENGINE_UNITY_IL2CPP) {
          if (!data_has("il2cpp_data") && !file_exists(path_join(exe_dir, "GameAssembly.dll"))) {
            add_missing(data + "/il2cpp_data and GameAssembly.dll (IL2CPP code)");
          }
        }
      }
    } else if (out_profile->engine_type == TRT_ENGINE_UNREAL) {
      // Payload closure: real Content/Paks tree (three levels down), or a
      // top-level/next-to-exe .pak/.utoc/.ucas drop with no Content dir.
      if (!unreal_payload.archives.empty()) {
        std::string order;
        const size_t shown = std::min<size_t>(unreal_payload.archives.size(), 8);
        for (size_t i = 0; i < shown; ++i) {
          order += (i ? ", " : "") + unreal_payload.archives[i];
        }
        if (unreal_payload.archives.size() > shown) {
          order += " (+" + std::to_string(unreal_payload.archives.size() - shown) +
                   " more)";
        }
        trt_core_log(("synthesizer: Unreal pak mount order for " + game_name +
                      ": " + order)
                         .c_str());
      } else if (unreal_payload.content_dir && unreal_payload.content_has_file) {
        trt_core_log("synthesizer: Unreal payload uses loose Content assets "
                     "(no .pak/.utoc/.ucas under Content/Paks)");
      } else {
        add_missing(
            "Content/Paks/*.pak|.utoc|.ucas (Unreal engine payload) "
            "or a top-level *.pak");
      }
    } else if (out_profile->engine_type == TRT_ENGINE_FNA_XNA) {
      if (!file_suffix(".xnb") && find_dir(list_child_dirs(base_dir), "Content").empty()) {
        add_missing("Content/ (*.xnb assets)");
      }
    } else if (out_profile->engine_type == TRT_ENGINE_ADOBE_AIR) {
      if (!file_suffix(".swf") && !file_suffix("adobe air.dll") &&
          !file_suffix("adobe air") && find_dir(list_child_dirs(base_dir), "Adobe AIR").empty()) {
        add_missing("Adobe AIR captive runtime or .swf application assets");
      }
    } else if (out_profile->engine_type == TRT_ENGINE_GODOT &&
               !file_suffix(".pck")) {
      trt_core_log("synthesizer: godot payload assumed embedded in the exe "
                   "(no .pck beside it)");
    }
    out_profile->payload_complete = out_profile->missing_payload.empty();
    if (!out_profile->payload_complete) {
      std::string joined;
      for (const auto& m : out_profile->missing_payload)
        joined += (joined.empty() ? "" : " | ") + m;
      char line[900];
      snprintf(line, sizeof(line),
               "synthesizer: PAYLOAD INCOMPLETE for %s - missing %s",
               out_profile->main_exe_rel.c_str(), joined.c_str());
      trt_core_log(line);
    }
  }

  // 9. Shims: the bridge modules that will service this title's imports.
  auto add_shim = [&](const char* module, const char* bridge) {
    std::string s = std::string(module) + ":" + bridge;
    if (std::find(out_profile->synthetic_shims.begin(),
                  out_profile->synthetic_shims.end(), s) ==
        out_profile->synthetic_shims.end()) {
      out_profile->synthetic_shims.push_back(s);
    }
  };
  switch (out_profile->preferred_gfx) {
    case TRT_GFX_D3D12: add_shim("d3d12.dll", "bridge_d3d12"); break;
    case TRT_GFX_D3D9: add_shim("d3d9.dll", "bridge_d3d9"); break;
    case TRT_GFX_VULKAN: add_shim("vulkan-1.dll", "bridge_vulkan"); break;
    case TRT_GFX_OPENGL: add_shim("opengl32.dll", "bridge_opengl32"); break;
    default: add_shim("d3d11.dll", "bridge_d3d"); break;
  }
  if (imp_d9 && out_profile->preferred_gfx != TRT_GFX_D3D9) {
    add_shim("d3d9.dll", "bridge_d3d9"); // a D3D9 fallback path still runs
  }
  switch (out_profile->preferred_audio) {
    case TRT_AUDIO_FMOD:
      add_shim("fmod.dll", "bridge_fmod");
      add_shim("fmodstudio.dll", "bridge_fmod_studio");
      break;
    case TRT_AUDIO_WWISE: add_shim("aksoundengine.dll", "bridge_wwise"); break;
    case TRT_AUDIO_OPENAL: add_shim("openal32.dll", "bridge_openal"); break;
    case TRT_AUDIO_XAUDIO2: add_shim("xaudio2.dll", "bridge_audio"); break;
    default: add_shim("wasapi", "bridge_wasapi"); break;
  }
  if (has_steam_api) add_shim("steam_api64.dll", "bridge_steam");
  if (has_steam_client) add_shim("steamclient64.dll", "bridge_steam");
  if (mod_is("mss64.dll") || file_suffix("mss64.dll")) add_shim("mss64.dll", "bridge_miles");
  if (is_managed) add_shim("mscoree.dll", "mono_host");
  if (out_profile->engine_type == TRT_ENGINE_SOURCE ||
      out_profile->engine_type == TRT_ENGINE_ADOBE_AIR) {
    add_shim("dsound.dll", "bridge_dsound");
  }
  if (out_profile->engine_type == TRT_ENGINE_ADOBE_AIR) {
    add_shim("winmm.dll", "bridge_winmm");
  }
  if (mod_is("tbs.dll") ||
      aid == 2215430 || aid == 1817070 ||
      stem_lower == "ghostoftsushima" || stem_lower == "spider-man" ||
      file_suffix("pspcsdk.dll") || file_suffix("pspc_sdk.dll") ||
      mod_is("pspcsdk.dll")) {
    add_shim("tbs.dll", "bridge_sys_extras");
  }

  // Layer engine defaults and the installed title's research record over
  // the observed PE. Keep these hints separate from registered routes.
  auto append_csv = [](const char* csv, std::vector<std::string>& values) {
    if (!csv) return;
    std::string_view remaining(csv);
    while (!remaining.empty()) {
      const auto comma = remaining.find(',');
      const auto value = remaining.substr(0, comma);
      if (!value.empty() && std::find(values.begin(), values.end(), value) == values.end())
        values.emplace_back(value);
      if (comma == std::string_view::npos) break;
      remaining.remove_prefix(comma + 1);
    }
  };
  for (const auto& engine : k_engine_needs) {
    if (engine.engine_type != static_cast<int>(out_profile->engine_type)) continue;
    append_csv(engine.runtimes, out_profile->needs_runtimes);
    append_csv(engine.shims, out_profile->needs_bridge_hints);
    out_profile->needs_tfx_fg_enabled = (engine.tfx_fg_enabled != 0);
    if (engine.tfx_fg_depth && engine.tfx_fg_depth[0]) {
      out_profile->needs_tfx_fg_depth = engine.tfx_fg_depth;
    }
    if (engine.tfx_fg_reason && engine.tfx_fg_reason[0]) {
      out_profile->needs_tfx_fg_reason = engine.tfx_fg_reason;
    }
    break;
  }
  trt_game_needs needs;
  if (trt_game_needs_lookup_for_app(aid, game_name.c_str(),
                                    out_profile->main_exe_rel.c_str(), &needs)) {
    out_profile->needs_engine_detail = needs.engine_detail;
    out_profile->needs_anticheat = needs.anticheat;
    append_csv(needs.runtimes, out_profile->needs_runtimes);
    append_csv(needs.sources, out_profile->needs_sources);
    append_csv(needs.shims, out_profile->needs_bridge_hints);
    append_csv(needs.dll_overrides, out_profile->needs_dll_overrides);
    append_csv(needs.env_flags, out_profile->needs_env_flags);
    if (needs.tfx_fg_reason && needs.tfx_fg_reason[0]) {
      out_profile->needs_tfx_fg_enabled = needs.tfx_fg_enabled;
      out_profile->needs_tfx_fg_depth =
          (needs.tfx_fg_depth && needs.tfx_fg_depth[0]) ? needs.tfx_fg_depth : "flow-only";
      out_profile->needs_tfx_fg_reason = needs.tfx_fg_reason;
    } else if (needs.tfx_fg_enabled) {
      out_profile->needs_tfx_fg_enabled = true;
      if (needs.tfx_fg_depth && needs.tfx_fg_depth[0]) {
        out_profile->needs_tfx_fg_depth = needs.tfx_fg_depth;
      }
      out_profile->needs_tfx_fg_reason = "enabled in game-needs profile";
    }
    // Per-game DLL overrides reach the mount as shims: "module:bridge".
    // A module with a real bridge already registered is left alone by
    // load_shims_if_needed (never overrides a real bridge); a module
    // with no bridge gets a fail-visible STUB instead of dying at load.
    for (const auto& ov : out_profile->needs_dll_overrides) {
      size_t colon = ov.find(':');
      if (colon == std::string::npos || colon == 0 || colon + 1 >= ov.size()) continue;
      add_shim(ov.substr(0, colon).c_str(), ov.substr(colon + 1).c_str());
    }
    char line[640];
    snprintf(line, sizeof(line),
             "synthesizer: needs-db match for %s: %s (runtimes: %s)",
             game_name.c_str(), needs.engine_detail, needs.runtimes);
    trt_core_log(line);
  }

  std::unordered_set<std::string> bundled_modules;
  for (const auto& dependency : out_profile->dependencies) {
    if (dependency.probe == trt_import_probe::bundled)
      bundled_modules.insert(dependency.module);
  }
  for (const auto& module : out_profile->imported_modules) {
    const char* api_target = trt_apiset_target(module.c_str());
    const char* target = api_target ? api_target : module.c_str();
    if (trt_module_serviceable(target) || trt_runtime_depot_has_source(target) ||
        bundled_modules.contains(module)) continue;
    add_shim(module.c_str(), "synth_stub");
    out_profile->synthesized_modules.push_back(module);
  }

  // 10. Persist .tiramisu/profile.json (valid JSON: every string escaped) and
  //     .tiramisu/shims.txt. The preflight rewrites the same file with its
  //     verdict under "preflight".
  const auto& report_root = out_profile->report_dir.empty() ? base_dir : out_profile->report_dir;
  std::string meta_dir = path_join(report_root, ".tiramisu");
  if (!dry_run) {
    make_directory(meta_dir);
    if (!write_profile_json(report_root, out_profile, nullptr)) {
      trt_core_log("synthesizer: profile.json could not be written (game folder readonly?)");
    }

    std::string shims_path = path_join(meta_dir, "shims.txt");
    FILE* sf = fopen(shims_path.c_str(), "w");
    if (sf) {
      fprintf(sf, "# tiramisu shims for %s\n", game_name.c_str());
      for (const auto& s : out_profile->synthetic_shims) {
        fprintf(sf, "%s\n", s.c_str());
      }
      fclose(sf);
    }
  }

  // Build user-visible summary string
  char sum[512];
  snprintf(sum, sizeof(sum),
           "synthesizer: auto-configured %s -> %s [%s] gfx=%s audio=%s steam=%u imports=%zu sig=%s",
           game_name.c_str(), out_profile->main_exe_rel.c_str(),
           trt_engine_type_name(out_profile->engine_type),
           trt_graphics_api_name(out_profile->preferred_gfx),
           trt_audio_middleware_name(out_profile->preferred_audio),
           out_profile->steam_appid, out_profile->imported_modules.size(),
           !have_sig ? "none"
                     : (sig.unreal ? "unreal"
                                   : (sig.unity ? "unity"
                                                : (sig.godot ? "godot"
                                                             : (sig.gamemaker
                                                                    ? "gamemaker"
                                                                    : (sig.source
                                                                           ? "source"
                                                                           : (sig.xna ? "xna" : "none")))))));
  out_profile->summary = sum;
  trt_core_log(sum);

  return true;
}

bool trt_synthesize_engine(const char* game_dir, const char* target_exe_hint,
                           trt_engine_profile* out_profile) {
  return synthesize_engine(game_dir, target_exe_hint, out_profile, false);
}

bool trt_synthesize_engine_for_file(const char* exe_path,
                                    trt_engine_profile* out_profile) {
  if (!exe_path || !exe_path[0] || !out_profile) return false;
  std::string full_path = exe_path;
  size_t last_slash = full_path.find_last_of("/\\");
  std::string dir = last_slash == std::string::npos
                        ? "." : full_path.substr(0, std::max<size_t>(1, last_slash));
  std::string fn = (last_slash != std::string::npos) ? full_path.substr(last_slash + 1) : full_path;
  return synthesize_engine(dir.c_str(), fn.c_str(), out_profile, true);
}

bool trt_synthesize_mounted_launch(const trt_mounted_launch* launch, trt_engine_profile* out) {
  if (!launch || !launch->game_dir || !launch->relative_exe ||
      normalize_exe_hint(launch->relative_exe).empty()) return false;
  if (!launch->disc_image)
    return synthesize_engine(launch->game_dir, launch->relative_exe, out, false, launch);
  if (!launch->mounted_exe || !launch->mounted_exe[0]) return false;
  const std::string file = launch->mounted_exe;
  const auto slash = file.find_last_of("/\\");
  const std::string dir = slash == std::string::npos ? "." : file.substr(0, std::max<size_t>(1, slash));
  return synthesize_engine(dir.c_str(), file.substr(slash + 1).c_str(), out, true, launch);
}

int trt_autonomous_provision_runtime(const trt_backend* be, const trt_engine_profile* prof) {
  if (be) {
    trt_core_set_backend(be);
  }

  // 1. Ensure all graphics backends & translation layers are provisioned
  trt_bridge_register_d3d();
  trt_bridge_register_d3d12();
  trt_bridge_register_d3d9();
  trt_bridge_register_d3dx9();
  trt_bridge_register_d3d8();
  trt_bridge_register_ddraw();
  trt_bridge_register_vulkan();
  trt_bridge_register_opengl32();
  trt_bridge_register_nvapi();
  trt_bridge_register_d3dx();
  trt_bridge_register_gdiplus();

  // 2. Ensure audio middleware is provisioned
  trt_bridge_register_audio();
  trt_bridge_register_dsound();
  trt_bridge_register_openal();
  trt_bridge_register_wasapi();
  trt_bridge_register_fmod();
  trt_bridge_register_wwise();
  trt_bridge_register_mmedia();

  // 3. Ensure game & video middleware are provisioned
  trt_bridge_register_bink();
  trt_bridge_register_criware();
  trt_bridge_register_miles();
  trt_bridge_register_oodle();
  trt_bridge_register_dstorage();
  trt_bridge_register_mf();
  trt_bridge_register_directshow();

  // 4. Ensure input & platform bridges are provisioned
  trt_bridge_register_gameinput();
  trt_bridge_register_xinput();
  trt_bridge_register_dinput();
  trt_bridge_register_hid();
  trt_bridge_register_winrt();
  trt_bridge_register_steam();
  trt_bridge_register_eos();
  trt_bridge_register_vivox_playfab();
  trt_bridge_register_comctl();
  trt_bridge_register_msi();
  trt_bridge_register_ktmw32();
  trt_bridge_register_wldap32();
  trt_bridge_register_directplay();
  trt_bridge_register_sys_extras();
  trt_bridge_register_avifil32();

  // 5. Ensure core OS subsystems & network/security bridges are provisioned
  trt_bridge_register_psapi();
  trt_bridge_register_ws2();
  trt_bridge_register_ole();
  trt_bridge_register_shell();
  trt_bridge_register_shlwapi();
  trt_bridge_register_actctx();
  trt_bridge_register_imm32();
  trt_bridge_register_wininet();
  trt_bridge_register_winhttp();
  trt_bridge_register_urlmon();
  trt_bridge_register_dmusic();
  trt_bridge_register_net_services();
  trt_bridge_register_mfc();
  trt_bridge_register_iphlpapi();
  trt_bridge_register_crypt32();
  trt_bridge_register_prng();
  trt_bridge_register_dbghelp();
  trt_bridge_register_winmm();
  trt_bridge_register_gdi();
  trt_bridge_register_version();

  if (!prof) return 0;

  char log_buf[512];
  snprintf(log_buf, sizeof(log_buf),
           "trt: [ENGINE SYNTHESIZER] registered built-in routes for %s (engine=%s, gfx=%s, audio=%s)",
           prof->game_name.empty() ? "<unknown>" : prof->game_name.c_str(),
           trt_engine_type_name(prof->engine_type),
           trt_graphics_api_name(prof->preferred_gfx),
           trt_audio_middleware_name(prof->preferred_audio));
  trt_core_log(log_buf);

  return 0;
}

// Engine-owned settings file: the place an engine reads its screen from on
// start, independent of the command line it was given. Unreal reads
// Saved/Config/<platform>/GameUserSettings.ini; without it the title boots on
// its own defaults (4K, high VRAM) whatever -ResX was passed.
extern "C" int trt_engine_write_user_settings(const trt_engine_profile* prof,
                                              const char* drive_c,
                                              char* out_path,
                                              size_t out_path_cap) {
  if (!prof || !drive_c || !drive_c[0]) return 0;
  if (prof->engine_type != TRT_ENGINE_UNREAL) return 0;
  std::string name = prof->game_name.empty() ? std::string("Game") : prof->game_name;
  for (char& c : name) {
    if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' ||
        c == '<' || c == '>' || c == '|')
      c = '_';
  }
  const char* const k_platforms[] = {"WindowsNoEditor", "Windows"};
  int wrote = 0;
  for (const char* plat : k_platforms) {
    std::string dir = drive_c;
    dir = path_join(dir, "Users");
    dir = path_join(dir, "Player");
    dir = path_join(dir, "AppData");
    dir = path_join(dir, "Local");
    dir = path_join(dir, name);
    dir = path_join(dir, "Saved");
    dir = path_join(dir, "Config");
    dir = path_join(dir, plat);
    // WindowsNoEditor is the path packaged UE4/UE5 builds read; the legacy
    // Windows config path is only seeded when the project already has one.
    if (strcmp(plat, "Windows") == 0 && !dir_exists(dir)) continue;
    if (!make_dirs(dir)) continue;
    const std::string file = path_join(dir, "GameUserSettings.ini");
    // Seed defaults on first launch. The game owns the file from then on.
    FILE* f = fopen(file.c_str(), "wx");
    if (!f) continue;
    const std::vector<unreal_setting_kv> keys =
        unreal_user_settings_keys(prof->screen_width, prof->screen_height,
                                  prof->fullscreen);
    const std::string body = unreal_user_settings_ini(keys);
    const bool body_ok = fputs(body.c_str(), f) >= 0 && ferror(f) == 0;
    const bool close_ok = fclose(f) == 0;
    if (!body_ok || !close_ok) {
      remove(file.c_str());
      continue;
    }
    // Every key written is named, with the file that received it.
    trt_core_log(("synthesizer: GameUserSettings.ini keys for " + name + " [" +
                  file + "]: " + unreal_user_settings_keylog(keys))
                     .c_str());
    if (wrote == 0 && out_path && out_path_cap)
      snprintf(out_path, out_path_cap, "%s", file.c_str());
    ++wrote;

    // Ensure XInput.ForceControllerStateUpdate=1 is set in Engine.ini so
    // Unreal polls gamepads continuously without requiring a WM_DEVICECHANGE
    // notification broadcast (which the sandbox container does not dispatch).
    const std::string engine_ini = path_join(dir, "Engine.ini");
    bool has_xinput_force = false;
    if (FILE* fe_read = fopen(engine_ini.c_str(), "rb")) {
      char ebuf[2048];
      size_t er = fread(ebuf, 1, sizeof(ebuf) - 1, fe_read);
      fclose(fe_read);
      ebuf[er] = '\0';
      if (strstr(ebuf, "ForceControllerStateUpdate") != nullptr) {
        has_xinput_force = true;
      }
    }
    if (!has_xinput_force) {
      if (FILE* fe_app = fopen(engine_ini.c_str(), "a+")) {
        fprintf(fe_app, "\n[SystemSettings]\nXInput.ForceControllerStateUpdate=1\n");
        fclose(fe_app);
      }
    }
  }
  if (wrote) {
    char line[600];
    snprintf(line, sizeof(line),
             "synthesizer: wrote %dx%d %s user settings for %s (%d platform file%s)",
             prof->screen_width, prof->screen_height,
             prof->fullscreen ? "fullscreen" : "windowed", name.c_str(), wrote,
             wrote == 1 ? "" : "s");
    trt_core_log(line);
  }
  return wrote ? 1 : 0;
}

// ---------------------------------------------------------------------------
// Launch preflight
// ---------------------------------------------------------------------------
static int preflight_core_module(const char* m) {
  // Modules whose absence changes what the game does (vs. a cosmetic feature).
  static const char* const k_core[] = {
      "d3d8.dll",      "d3d9.dll",       "d3d10.dll",
      "d3d10_1.dll",   "d3d11.dll",      "d3d12.dll",
      "dxgi.dll",      "ddraw.dll",      "opengl32.dll",
      "vulkan-1.dll",  "xinput1_3.dll",  "xinput1_4.dll",
      "xinput9_1_0.dll", "gameinput.dll", "dsound.dll",
      "xaudio2_6.dll", "xaudio2_7.dll",  "xaudio2_8.dll",
      "xaudio2_9.dll", "fmod.dll",       "fmod64.dll",
      "fmodstudio.dll", "fmodstudio64.dll", "aksoundengine.dll",
      "openal32.dll",  "mfplat.dll",     "mfreadwrite.dll",
      "bink2w64.dll",  "binkw64.dll",    "mss64.dll",
      "cri_ware_unity.dll", "dstorage.dll",
  };
  for (const char* c : k_core)
    if (strcmp(c, m) == 0) return 1;
  return 0;
}

extern "C" const char* trt_preflight_blocker_name(unsigned flag) {
  switch (flag) {
    case TRT_PRE_NOT_A_PE: return "not_a_pe";
    case TRT_PRE_PAYLOAD_MISSING: return "payload_missing";
    case TRT_PRE_MANAGED_HOST: return "no_managed_host";
    case TRT_PRE_NO_GFX_DEVICE: return "no_gfx_device";
    case TRT_PRE_GFX_NOT_EXECUTED: return "gfx_not_executed";
    case TRT_PRE_NO_COMPOSITOR: return "no_compositor";
    case TRT_PRE_ANTI_CHEAT: return "anti_cheat";
    case TRT_PRE_UNMET_NEEDS: return "unmet_needs";
    case TRT_PRE_STUB_MODULES: return "stub_modules";
    case TRT_PRE_COPY_PROTECTION: return "copy_protection";
    case TRT_PRE_DIRECTPLAY: return "directplay";
    default: return "unknown";
  }
}

extern "C" void trt_preflight_set_build_version(const char* version) {
  g_preflight_build_version = version ? version : "";
}

extern "C" bool trt_anti_cheat_module_name(const char* module_name) {
  return module_name && anti_cheat_module_lower(lower_str(module_name));
}
extern "C" bool trt_anti_cheat_file_name(const char* relative_path) {
  return relative_path && anti_cheat_file_lower(lower_str(relative_path));
}
extern "C" bool trt_copy_protection_section_name(const char* section_name) {
  return section_name &&
         copy_protection_section_lower(lower_str(section_name));
}
extern "C" bool trt_copy_protection_file_name(const char* relative_path) {
  return relative_path &&
         copy_protection_file_lower(lower_str(relative_path));
}
extern "C" bool trt_directplay_module_name(const char* module_name) {
  return module_name && directplay_module_lower(lower_str(module_name));
}
extern "C" bool trt_directshow_module_name(const char* module_name) {
  return module_name && directshow_module_lower(lower_str(module_name));
}
extern "C" bool trt_directmusic_module_name(const char* module_name) {
  return module_name && directmusic_module_lower(lower_str(module_name));
}

extern "C" int trt_engine_launch_preflight(const trt_engine_profile* prof,
                                           const trt_host_caps* caps,
                                           trt_preflight_report* out) {
  if (!out) return 0;
  out->blockers = 0;
  out->lines.clear();
  out->notes.clear();
  out->runnable = false;
  if (!prof) return 0;
  static const trt_host_caps k_no_caps{};
  const trt_host_caps* c = caps ? caps : &k_no_caps;
  const std::string name = prof->game_name.empty() ? prof->main_exe_rel
                                                   : prof->game_name;

  auto block = [&](unsigned flag, const std::string& text) {
    out->blockers |= flag;
    out->lines.push_back(std::string(trt_preflight_blocker_name(flag)) + ": " + text);
  };
  auto note = [&](const std::string& text) { out->notes.push_back(text); };
  auto join = [](const std::vector<std::string>& v, size_t max) {
    std::string s;
    for (size_t i = 0; i < v.size() && i < max; ++i)
      s += (i ? ", " : "") + v[i];
    if (v.size() > max) {
      char tail[32];
      snprintf(tail, sizeof(tail), " (+%zu more)", v.size() - max);
      s += tail;
    }
    return s;
  };

  // 1. Can this binary be executed at all?
  if (!prof->pe_scanned) {
    block(TRT_PRE_NOT_A_PE,
          "the main executable was never read as a PE (" + prof->main_exe_rel + ")");
  } else if (!prof->is_pe32 && !prof->is_pe64 && !prof->is_managed) {
    block(TRT_PRE_NOT_A_PE,
          "not an x86/x64 image (ARM64 or unrecognised machine): no engine "
          "in this build executes it");
  }

  // 2. Is the engine's own data beside the exe?
  if (!prof->payload_complete) {
    if (prof->missing_payload.empty()) {
      block(TRT_PRE_PAYLOAD_MISSING, "engine payload is incomplete");
    } else {
      for (const auto& m : prof->missing_payload)
        block(TRT_PRE_PAYLOAD_MISSING, "missing " + m);
    }
  }

  // 3. Managed code needs the Mono host.
  if (prof->is_managed && !c->mono_host) {
    block(TRT_PRE_MANAGED_HOST,
          "managed (.NET) image but this build links no Mono host: the entry "
          "point is mscoree!<Flavor>Main and cannot run natively");
  } else if (prof->is_managed) {
    note("managed image: Main runs under the Mono host");
  }

  // 4. Is the chosen graphics API executed or only recorded?
  auto graphics_unavailable = [&](unsigned bit, const char* reason) {
    if (prof->graphics_from_delay_imports)
      note(std::string("Delay-loaded graphics hint: ") + reason);
    else
      block(bit, reason);
  };
  switch (prof->preferred_gfx) {
    case TRT_GFX_D3D11:
      if (!c->d3d11_device)
        graphics_unavailable(TRT_PRE_NO_GFX_DEVICE,
              "D3D11 selected but no host device exists: D3D11CreateDevice "
              "returns DXGI_ERROR_UNSUPPORTED at the first call");
      break;
    case TRT_GFX_D3D9:
      if (!c->d3d11_device)
        graphics_unavailable(TRT_PRE_NO_GFX_DEVICE,
              "D3D9 selected: it draws through the D3D11 host, which has no device");
      break;
    case TRT_GFX_VULKAN:
      if (!c->d3d11_device)
        graphics_unavailable(TRT_PRE_NO_GFX_DEVICE,
              "Vulkan selected: it is translated onto D3D11, which has no host device");
      break;
    case TRT_GFX_D3D12:
      if (prof->engine_type == TRT_ENGINE_UNREAL) {
        note("Unreal did not accept a D3D11 route: only the D3D12 RHI "
             "remains, which is recorded here rather than submitted");
      }
      if (!c->d3d12_device)
        graphics_unavailable(TRT_PRE_GFX_NOT_EXECUTED,
              "D3D12 selected: command lists are recorded, not submitted - "
              "nothing is drawn");
      break;
    case TRT_GFX_OPENGL:
      if (!c->opengl_renderer)
        graphics_unavailable(TRT_PRE_GFX_NOT_EXECUTED,
              "OpenGL selected but the WGL bridge has no active render backend");
      break;
    default:
      graphics_unavailable(TRT_PRE_NO_GFX_DEVICE, "no graphics API could be resolved for this title");
      break;
  }
  if (!c->compositor) {
    block(TRT_PRE_NO_COMPOSITOR,
          "no compositor: frames are drawn offscreen and no window appears");
  }
  if (!c->audio_device) note("no audio endpoint: the title runs silent (not fatal)");
  if (prof->is_pe32)
    note("PE32: runs on the x86 engine, whose 3D surface is the translated path only");

  // 5. Anti-cheat and known stub routes. A missing route can still resolve
  //    through the guest's own DLLs or an available host provider.
  std::vector<std::string> ac, stub_core, optional_stubs;
  auto on_disk = [&](const std::string& m) {
    for (const std::string* dir : {&prof->game_dir}) {
      if (!dir || dir->empty()) continue;
      const std::string p = path_join(*dir, m);
      if (file_exists(p) || file_exists(p + ".dll")) return true;
    }
    if (!prof->main_exe_abs.empty()) {
      const size_t sl = prof->main_exe_abs.find_last_of("/\\");
      const std::string p = sl == std::string::npos
                                ? path_join(std::string("."), m)
                                : path_join(prof->main_exe_abs.substr(0, sl), m);
      if (file_exists(p) || file_exists(p + ".dll")) return true;
    }
    return false;
  };
  auto bundled_modules_present = [&](const std::string& module) {
    return std::any_of(prof->dependencies.begin(), prof->dependencies.end(),
                       [&](const trt_import_dependency& dependency) {
      return dependency.module == module && dependency.probe == trt_import_probe::bundled;
    });
  };
  size_t reported = 0;
  for (const auto& edge : prof->dependencies) {
    if (edge.probe != trt_import_probe::invalid_image &&
        edge.probe != trt_import_probe::wrong_architecture) continue;
    if (reported++ == 8) {
      out->notes.push_back("More bundled dependency issues are listed in profile.json");
      break;
    }
    out->notes.push_back(std::string(edge.startup ? "Startup" : "Delay-load") +
        " dependency " + edge.requester + " -> " + edge.candidate +
        (edge.probe == trt_import_probe::invalid_image
             ? " is unreadable or has an invalid PE header"
             : " has a different architecture from the executable"));
  }
  if (prof->dependency_edges_omitted) {
    out->notes.push_back("Dependency report capped; omitted edges: " +
                         std::to_string(prof->dependency_edges_omitted));
  }

  std::vector<std::string> directplay;
  std::vector<std::string> directmusic;
  std::vector<std::string> directshow;
  std::vector<std::string> net_probe;
  std::vector<std::string> net_services;
  for (const auto& m : prof->imported_modules) {
    if (m.empty()) continue;
    if (anti_cheat_module_lower(m)) ac.push_back(m);
    if (directplay_module_lower(m)) directplay.push_back(m);
    if (directmusic_module_lower(m)) directmusic.push_back(m);
    if (directshow_module_lower(m)) directshow.push_back(m);
    if (net_probe_module_lower(m)) net_probe.push_back(m);
    if (net_services_module_lower(m)) net_services.push_back(m);
    if (trt_runtime_depot_has_source(m.c_str()) && !on_disk(m)) {
      char path[1024];
      if (trt_runtime_find_depot_dll(m.c_str(), path, sizeof(path)) == 0 &&
          trt_runtime_verify_depot_file(m.c_str(), path))
        note(m + " has a verified DirectX June 2010 depot DLL for this architecture");
      else
        note(m + " can be supplied by the DirectX June 2010 runtime depot");
    }
    if (trt_module_route(m.c_str()) != TRT_ROUTE_STUB) continue;
    if (on_disk(m)) continue;  // the game's own binary, never a stub
    if (!preflight_core_module(m.c_str())) continue;
    if (prof->import_roles_scanned &&
        !std::binary_search(prof->startup_modules.begin(), prof->startup_modules.end(), m))
      optional_stubs.push_back(m);
    else
      stub_core.push_back(m);
  }
  if (!ac.empty()) {
    block(TRT_PRE_ANTI_CHEAT,
          "anti-cheat imported (" + join(ac, 3) +
              "): the kernel-level driver cannot exist here, the title refuses to start");
  } else if (!prof->anti_cheat_files.empty()) {
    block(TRT_PRE_ANTI_CHEAT,
          "anti-cheat present in the game folder (" +
              join(prof->anti_cheat_files, 3) +
              "): the kernel-level driver cannot exist here, the title refuses to start");
  }
  if (!prof->copy_protection_markers.empty()) {
    // Detection only. Copy protection is NOT SUPPORTED; there is no
    // circumvention path and none will be built.
    block(TRT_PRE_COPY_PROTECTION,
          "copy protection detected (" +
              join(prof->copy_protection_markers, 3) +
              "): the console cannot run it");
  }
  if (!directplay.empty()) {
    block(TRT_PRE_DIRECTPLAY,
          "DirectPlay multiplayer imported (" + join(directplay, 3) +
              "): DirectPlay is not supported here");
  }
  if (!directmusic.empty()) {
    // Not a blocker: the title runs, its DirectMusic score is silent.
    note("DirectMusic score unsupported (silent): imported (" +
         join(directmusic, 3) +
         "); no DirectMusic synthesizer here, music will not play");
  }
  if (!net_probe.empty()) {
    // Not a blocker: sensapi answers named-unknown when the WAN
    // probe fails, rasapi32 enumeration is truthful-empty.
    note("network probe imported (" + join(net_probe, 3) +
         "): connectivity state may report unknown, no dial-up/VPN "
         "connections exist here");
  }
  if (!net_services.empty()) {
    // Named reason, still not a blocker: the title runs, its
    // self-hosted server / Win32 WebSocket service does not.
    note("self-hosting HTTP server unsupported / uses Win32 "
         "WebSocket services, unsupported: imported (" +
         join(net_services, 3) +
         "); no HTTP server or Win32 WebSocket client here "
         "(WinHTTP WebSocket is available)");
  }
  // DirectShow is a note, not a blocker: the FilterGraph shell fails
  // RenderFile named (VFW_E_CANNOT_RENDER + EC_ERRORABORT) so titles
  // skip cutscenes; cutscene-only is the common case, not a whole-game
  // NOT SUPPORTED verdict.
  if (!directshow.empty()) {
    note("uses DirectShow video (" + join(directshow, 3) +
         ") -- cutscenes unsupported (skipped): no DirectShow "
         "decoder/renderer here, RenderFile fails named");
  }
  if (ac.empty() && prof->anti_cheat_files.empty() && prof->needs_anticheat) {
    block(TRT_PRE_ANTI_CHEAT,
          "anti-cheat known from the game-needs database (not an import of "
          "the main executable): the kernel-level driver cannot exist here, "
          "the title refuses to start");
  }
  if (!prof->needs_runtimes.empty()) {
    note("game-needs database: runtime hints " +
         join(prof->needs_runtimes, 4) +
         (prof->needs_engine_detail.empty()
              ? ""
              : " (" + prof->needs_engine_detail + ")"));
  }
  if (!prof->needs_runtimes.empty()) {
    // Research hints can name redistributables the selected image never calls.
    // Managed runtimes (xna/dotnet) with no Mono host still block: managed
    // code cannot run at all without a host. Module runtimes no longer block
    // (0.2.42.0): the mount already carries synthesized shims for every
    // unserviceable imported module, so the launch proceeds and a missing
    // module fails visibly at the call site instead of refusing to start.
    std::vector<std::string> unmet, unmet_soft, unverified;
    for (const auto& rt : prof->needs_runtimes) {
      if (rt == "xna" || rt.rfind("dotnet", 0) == 0) {
        if (!c->mono_host) unmet.push_back(rt + " (no Mono host)");
        continue;
      }
      const char* mods = nullptr;
      for (int i = 0; i < k_runtime_modules_count; ++i) {
        if (rt == k_runtime_modules[i].runtime) {
          mods = k_runtime_modules[i].modules;
          break;
        }
      }
      if (!mods) continue;  // fonts / OS-version verbs: no module surface
      std::vector<std::string> missing_startup, missing_optional;
      std::string ms = mods;
      size_t pos = 0;
      while (pos <= ms.size()) {
        size_t comma = ms.find(',', pos);
        std::string one =
            ms.substr(pos, comma == std::string::npos ? std::string::npos
                                                      : comma - pos);
        if (!one.empty()) {
          // The static catalog misses runtime registrations and dll_alias
          // entries (e.g. msvcp140.dll -> msvcp140_app.dll): judge by the
          // loader's own resolve discipline, not the catalog alone.
          char depot_path[1024];
          const bool from_depot =
              trt_runtime_find_depot_dll(one.c_str(), depot_path, sizeof(depot_path)) == 0 &&
              trt_runtime_verify_depot_file(one.c_str(), depot_path);
          if (!trt_module_serviceable(one.c_str()) &&
              !bundled_modules_present(one) &&
              !trt_has_system_runtime(one.c_str(), false) && !from_depot) {
            if (std::binary_search(prof->startup_modules.begin(),
                                   prof->startup_modules.end(), one))
              missing_startup.push_back(one);
            else
              missing_optional.push_back(one);
          }
        }
        if (comma == std::string::npos) break;
        pos = comma + 1;
      }
      if (!missing_startup.empty()) unmet_soft.push_back(rt + " (" + join(missing_startup, 4) + ")");
      if (!missing_optional.empty()) unverified.push_back(rt + " (" + join(missing_optional, 4) + ")");
    }
    if (!unmet.empty()) {
      block(TRT_PRE_UNMET_NEEDS,
            "game-needs database: no provider candidates for required runtimes (" +
                join(unmet, 3) + ")");
    }
    if (!unmet_soft.empty())
      note("Launching on synthesized shims for runtimes without a provider (" +
           join(unmet_soft, 3) +
           "): calls into them fail visibly instead of refusing to start");
    if (!unverified.empty())
      note("Runtime hints outside the startup graph without a visible provider (" +
           join(unverified, 3) + ")");
  }
  if (!stub_core.empty()) {
    block(TRT_PRE_STUB_MODULES,
          "graphics/audio imports bind to stubs (" + join(stub_core, 4) +
              "): their calls answer zero instead of drawing or playing");
  }
  if (!optional_stubs.empty())
    note("delay-loaded graphics/audio imports have only stub providers (" +
         join(optional_stubs, 4) + ")");
  // Non-graphics modules registered as stubs are deliberately not listed: the
  // OS surface (advapi32/user32/ws2_32) is registered by the host's own bridge
  // pass, and naming it here would blame a stub for a module that is served.

  if (!prof->synthesized_modules.empty()) {
    note("fallback candidates (" +
         join(prof->synthesized_modules, 4) +
         "): unresolved imports can reach fail-visible placeholders");
  }

  // 6. Advisory facts that change online behaviour, not launches.
  if (prof->has_steam && !prof->steam_appid) {
    note("No usable Steam AppID in install metadata. Steam services stay disabled.");
  }

  out->runnable = (out->blockers == 0);
  if (getenv("TRT_SYNTH_DRY_RUN") == nullptr) {
    const auto& report_root = prof->report_dir.empty() ? prof->game_dir : prof->report_dir;
    if (!write_profile_json(report_root, prof, out)) {
      out->notes.push_back("profile.json could not be written");
    }
  }

  int nblock = 0;
  for (unsigned b = out->blockers; b; b &= (b - 1)) ++nblock;
  for (const auto& line : out->lines) {
    trt_core_log(("trt: [PREFLIGHT] " + name + " " + line).c_str());
  }
  char summary[512];
  if (nblock == 0) {
    snprintf(summary, sizeof(summary),
             "trt: [PREFLIGHT] %s: launchable on this host (gfx=%s, audio=%s, %zu note(s))",
             name.c_str(), trt_graphics_api_name(prof->preferred_gfx),
             trt_audio_middleware_name(prof->preferred_audio), out->notes.size());
  } else {
    snprintf(summary, sizeof(summary),
             "trt: [PREFLIGHT] %s: %d blocker(s), %zu note(s) - %s",
             name.c_str(), nblock, out->notes.size(),
             out->lines.empty() ? "" : out->lines[0].c_str());
  }
  trt_core_log(summary);
  return nblock;
}

} // extern "C"

