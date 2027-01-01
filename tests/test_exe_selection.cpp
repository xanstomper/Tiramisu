// tiramisu/tests/test_exe_selection.cpp
// Offline checks for the host's automatic main-executable ranking
// (src/host/exe_selection.h): known auxiliary binaries are rejected, generic
// launchers are deprioritized below the real game binary, Unreal shipping
// builds and 64-bit layouts win, and the PE machine is read correctly.
#include "../src/host/exe_selection.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>

using longan::is_junk_exe;
using longan::is_wrapper_exe;
using longan::read_pe_machine;
using longan::score_exe_candidate;

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg)                          \
  do {                                            \
    if (cond) {                                   \
      ++g_pass;                                   \
      printf("PASS %s\n", msg);                   \
    } else {                                      \
      ++g_fail;                                   \
      printf("FAIL %s\n", msg);                   \
    }                                             \
  } while (0)

namespace {

std::string write_pe(const std::string& dir, const char* name, uint16_t machine) {
  const std::string path = dir + "/" + name;
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return {};
  unsigned char buf[0x40 + 6] = {};
  buf[0] = 'M';
  buf[1] = 'Z';
  buf[0x3C] = 0x40;  // e_lfanew
  buf[0x40] = 'P';
  buf[0x41] = 'E';
  buf[0x42] = 0;
  buf[0x43] = 0;
  buf[0x44] = (unsigned char)(machine & 0xff);
  buf[0x45] = (unsigned char)(machine >> 8);
  std::fwrite(buf, 1, sizeof(buf), f);
  std::fclose(f);
  return path;
}

}  // namespace

int main() {
  // Auxiliary binaries must never be auto-selected.
  CHECK(is_junk_exe("UnityCrashHandler64.exe"), "Unity crash handler rejected");
  CHECK(is_junk_exe("CrashReportClient.exe"), "Unreal crash reporter rejected");
  CHECK(is_junk_exe("UE4PrereqSetup_x64.exe"), "UE prereq installer rejected");
  CHECK(is_junk_exe("vcredist_x64.exe"), "vcredist rejected");
  CHECK(is_junk_exe("DXSETUP.exe"), "DXSETUP rejected");
  CHECK(is_junk_exe("unins000.exe"), "uninstaller rejected");
  CHECK(is_junk_exe("dotnetfx45.exe"), "dotnet installer rejected");
  CHECK(is_junk_exe("SteamService.exe"), "Steam service rejected");
  CHECK(is_junk_exe("bootstrap.exe"), "bootstrapper rejected");
  CHECK(is_junk_exe("GameUpdater.exe"), "self-updater rejected");
  CHECK(!is_junk_exe("Cuphead.exe"), "real game binary is not junk");
  CHECK(!is_junk_exe("MyGame-Win64-Shipping.exe"), "shipping binary is not junk");

  // Generic wrappers are recognized (but remain launchable).
  CHECK(is_wrapper_exe("launcher.exe"), "launcher recognized");
  CHECK(is_wrapper_exe("Launcher_x64.exe"), "launcher_x64 recognized");
  CHECK(is_wrapper_exe("config.exe"), "config recognized");
  CHECK(is_wrapper_exe("settings.exe"), "settings recognized");
  CHECK(is_wrapper_exe("options.exe"), "options recognized");
  CHECK(!is_wrapper_exe("Cuphead.exe"), "game exe is not a wrapper");
  CHECK(!is_wrapper_exe("MyGame-Win64-Shipping.exe"),
        "shipping exe is not a wrapper");

  // Cuphead: the real binary beats launcher.exe even from the same folder.
  const int cuphead = score_exe_candidate("Cuphead.exe", "Cuphead", 0, 0x8664);
  const int launcher = score_exe_candidate("launcher.exe", "Cuphead", 0, 0x8664);
  CHECK(cuphead > launcher, "Cuphead.exe outranks launcher.exe");

  // Unreal: the -Win64-Shipping binary beats both the game-named stub and
  // the launcher.
  const int shipping =
      score_exe_candidate("MyGame\\Binaries\\Win64\\MyGame-Win64-Shipping.exe",
                          "MyGame", 2, 0x8664);
  const int unreal_launcher =
      score_exe_candidate("launcher.exe", "MyGame", 0, 0x8664);
  const int unreal_named = score_exe_candidate("MyGame.exe", "MyGame", 0, 0x8664);
  CHECK(shipping > unreal_launcher, "Win64-Shipping outranks launcher");
  CHECK(shipping > unreal_named, "Win64-Shipping outranks a generic named exe");

  // Unity: only the crash handler and the game exist; the handler is junk so
  // the game wins by exclusion (the scanner drops junk before scoring).
  CHECK(is_junk_exe("UnityCrashHandler64.exe"), "Unity handler dropped");
  CHECK(score_exe_candidate("MyUnityGame.exe", "MyUnityGame", 0, 0x8664) >
            score_exe_candidate("launcher.exe", "MyUnityGame", 0, 0x8664),
        "Unity game outranks its launcher");

  // Hades: x64 layout beats x86 when the PE machine is unknown (path hint)
  // and when it is known.
  const int hades_x64_path =
      score_exe_candidate("x64\\Hades.exe", "Hades", 1, 0);
  const int hades_x86_path =
      score_exe_candidate("x86\\Hades.exe", "Hades", 1, 0);
  CHECK(hades_x64_path > hades_x86_path, "x64 path outranks x86 path");
  const int hades_x64 = score_exe_candidate("Hades.exe", "Hades", 0, 0x8664);
  const int hades_x86 = score_exe_candidate("Hades.exe", "Hades", 0, 0x014c);
  CHECK(hades_x64 > hades_x86, "PE64 outranks PE32 for the same name");

  // A real root game binary must not lose to a helper buried in an x64
  // layout folder.
  const int root_game = score_exe_candidate("Game.exe", "Game", 0, 0);
  const int nested_helper = score_exe_candidate("x64\\helper.exe", "Game", 1, 0);
  CHECK(root_game > nested_helper, "root game binary beats nested x64 helper");

  // read_pe_machine: x64, x86, and rejection of missing / non-PE files.
  char tmpl[] = "/tmp/trt_exe_sel.XXXXXX";
  char* dir = mkdtemp(tmpl);
  CHECK(dir != nullptr, "temp dir created");
  if (dir) {
    const std::string pe64 = write_pe(dir, "x64.exe", 0x8664);
    const std::string pe32 = write_pe(dir, "x86.exe", 0x014c);
    const std::string arm = write_pe(dir, "arm.exe", 0xaa64);
    const std::string junk = std::string(dir) + "/notpe.exe";
    FILE* nf = std::fopen(junk.c_str(), "wb");
    if (nf) {
      std::fputs("MZ not a real PE header", nf);
      std::fclose(nf);
    }
    CHECK(read_pe_machine(pe64) == 0x8664, "reads PE64 machine");
    CHECK(read_pe_machine(pe32) == 0x014c, "reads PE32 machine");
    CHECK(read_pe_machine(arm) == 0xaa64, "reads ARM64 machine");
    CHECK(read_pe_machine(junk) == 0, "non-PE returns 0");
    CHECK(read_pe_machine(std::string(dir) + "/missing.exe") == 0,
          "missing file returns 0");
    std::remove(pe64.c_str());
    std::remove(pe32.c_str());
    std::remove(arm.c_str());
    std::remove(junk.c_str());
    rmdir(dir);
  }

  printf("RESULT: %s (%d passed, %d failed)\n", g_fail ? "FAIL" : "ALL PASS",
         g_pass, g_fail);
  return g_fail ? 1 : 0;
}
