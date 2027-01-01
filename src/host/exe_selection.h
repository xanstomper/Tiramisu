// tiramisu/src/host/exe_selection.h
// Pure, deterministic ranking of candidate game executables. No Windows
// headers and no filesystem assumptions, so the same rules can be unit
// tested offline and reused by the shelf scanner, the ISO scanner, and the
// LAN dashboard uploader.
//
// The goal is to auto-select the real game binary (Cuphead.exe,
// Foo-Win64-Shipping.exe) instead of an auxiliary one (launcher.exe,
// UnityCrashHandler64.exe, a redist installer) and to prefer a 64-bit
// binary when a title ships both x64 and x86 layouts. An explicit user
// choice (tiramisu_exe.txt / a saved shelf pick) is applied by the caller
// after ranking, so it always wins.
#ifndef TIRAMISU_EXE_SELECTION_H
#define TIRAMISU_EXE_SELECTION_H

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <string>

namespace longan {

// Lowercase an ASCII string in place-style (locale independent).
inline std::string lower_ascii(std::string s) {
  for (char& c : s) c = (char)std::tolower((unsigned char)c);
  return s;
}

namespace exe_selection_detail {

inline bool contains(const std::string& haystack, const char* needle) {
  return haystack.find(needle) != std::string::npos;
}

// Path portion after the last separator, lowercased, with ".exe" removed.
inline std::string stem_of(const std::string& rel_low) {
  std::string stem = rel_low;
  const size_t slash = stem.find_last_of("/\\");
  if (slash != std::string::npos) stem = stem.substr(slash + 1);
  const size_t dot = stem.rfind('.');
  if (dot != std::string::npos && stem.size() - dot == 4) stem = stem.substr(0, dot);
  return stem;
}

}  // namespace exe_selection_detail

// Known non-game binaries that must never be auto-selected as the main
// executable: crash reporters, prereq/redist installers, uninstallers,
// anti-cheat services, and self-updaters. A user override can still launch
// one by exact path, but automatic selection skips them.
inline bool is_junk_exe(const std::string& fname) {
  const std::string s = lower_ascii(fname);
  return exe_selection_detail::contains(s, "unitycrashhandler") ||
         exe_selection_detail::contains(s, "crashreport") ||
         exe_selection_detail::contains(s, "crashpad") ||
         exe_selection_detail::contains(s, "setup") ||
         exe_selection_detail::contains(s, "install") ||
         exe_selection_detail::contains(s, "prereq") ||
         exe_selection_detail::contains(s, "redist") ||
         exe_selection_detail::contains(s, "dxwebsetup") ||
         exe_selection_detail::contains(s, "dotnet") ||
         exe_selection_detail::contains(s, "steamservice") ||
         exe_selection_detail::contains(s, "steam_service") ||
         exe_selection_detail::contains(s, "bootstrap") ||
         exe_selection_detail::contains(s, "updater") ||
         exe_selection_detail::contains(s, "unins") ||
         exe_selection_detail::contains(s, "easyanticheat") ||
         exe_selection_detail::contains(s, "battleye") ||
         exe_selection_detail::contains(s, "beservice") ||
         exe_selection_detail::contains(s, "vanguard") ||
         exe_selection_detail::contains(s, "ricochet") ||
         exe_selection_detail::contains(s, "xigncode") ||
         exe_selection_detail::contains(s, "nprotect") ||
         exe_selection_detail::contains(s, "gameguard") ||
         exe_selection_detail::contains(s, "punkbuster");
}

// Generic launcher/config wrapper binaries. These stay launchable (a game
// whose only entry point really is a launcher still works) but rank below a
// real game-named binary whenever one exists.
inline bool is_wrapper_exe(const std::string& fname) {
  const std::string stem = exe_selection_detail::stem_of(lower_ascii(fname));
  return stem == "launcher" || stem == "launcher_x64" || stem == "launcher_x86" ||
         stem == "config" || stem == "settings" || stem == "options" ||
         stem == "gameconfig" || stem == "gameoptions" ||
         exe_selection_detail::contains(stem, "launcher");
}

// Read the PE machine field (0x8664 x64, 0x014c x86, 0xaa64 ARM64) from a
// file. Returns 0 when the file is missing, truncated, or not a PE. Reads
// only the DOS stub and COFF header, cross-platform, no Windows headers.
inline uint16_t read_pe_machine(const std::string& path) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return 0;
  unsigned char dos[0x40] = {};
  const size_t got = std::fread(dos, 1, sizeof(dos), f);
  if (got < sizeof(dos) || dos[0] != 'M' || dos[1] != 'Z') {
    std::fclose(f);
    return 0;
  }
  const uint32_t pe_off = (uint32_t)dos[0x3C] | ((uint32_t)dos[0x3D] << 8) |
                          ((uint32_t)dos[0x3E] << 16) |
                          ((uint32_t)dos[0x3F] << 24);
  if (pe_off > 0x100000u || std::fseek(f, (long)pe_off, SEEK_SET) != 0) {
    std::fclose(f);
    return 0;
  }
  unsigned char pe[6] = {};
  const size_t n = std::fread(pe, 1, sizeof(pe), f);
  std::fclose(f);
  if (n != sizeof(pe) || pe[0] != 'P' || pe[1] != 'E' || pe[2] != 0 || pe[3] != 0)
    return 0;
  return (uint16_t)((uint16_t)pe[4] | ((uint16_t)pe[5] << 8));
}

// Score a candidate executable; higher ranks better. `rel` is the path
// relative to the game root and may use either separator. `game_name` is the
// shelf title / folder name. `depth` is the directory depth from the root.
// `pe_machine` is the on-disk PE machine, or 0 when unknown (e.g. inside an
// ISO, where the path layout is the only signal).
inline int score_exe_candidate(const std::string& rel,
                               const std::string& game_name,
                               int depth,
                               uint16_t pe_machine) {
  std::string rel_low = lower_ascii(rel);
  for (char& c : rel_low)
    if (c == '\\') c = '/';
  const std::string stem = exe_selection_detail::stem_of(rel_low);
  const std::string g_low = lower_ascii(game_name);

  int score = 0;
  if (depth == 0) score += 60;
  else if (depth == 1) score += 30;

  // Name affinity with the shelf title.
  if (!g_low.empty()) {
    if (stem == g_low) score += 500;
    if (stem == g_low + "-win64-shipping") score += 550;
    if (exe_selection_detail::contains(stem, g_low.c_str())) score += 120;
  }

  // Unreal-style shipping binaries are the real game.
  if (stem.size() > 15 && stem.rfind("-win64-shipping") == stem.size() - 15)
    score += 300;
  else if (exe_selection_detail::contains(stem, "-shipping"))
    score += 120;

  // Engine build-layout hints: "Binaries/Win64", "Bin/x64", and the common
  // "x64/"/"win64/" folders (Hades, Terraria, Stardew).
  if (exe_selection_detail::contains(rel_low, "binaries/win64") ||
      exe_selection_detail::contains(rel_low, "bin/win64") ||
      exe_selection_detail::contains(rel_low, "bin/x64"))
    score += 900;
  else if (exe_selection_detail::contains(rel_low, "/x64/") ||
           exe_selection_detail::contains(rel_low, "/win64/") ||
           rel_low.rfind("x64/", 0) == 0 || rel_low.rfind("win64/", 0) == 0)
    score += 300;
  if (exe_selection_detail::contains(rel_low, "/x86/") ||
      rel_low.rfind("x86/", 0) == 0)
    score -= 100;

  // A real game binary outranks a generic launcher/config wrapper.
  if (is_wrapper_exe(rel_low)) score -= 800;

  // Prefer 64-bit over 32-bit; ARM64 is unsupported by the loader.
  if (pe_machine == 0x8664)
    score += 400;
  else if (pe_machine == 0xaa64)
    score -= 1000;

  return score;
}

}  // namespace longan

#endif  // TIRAMISU_EXE_SELECTION_H
