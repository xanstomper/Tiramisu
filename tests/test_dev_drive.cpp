// tiramisu/tests/test_dev_drive.cpp
// Offline gate for issue #21 (Dev Mode D: drive games storage).
//
// What CANNOT run on Linux and is therefore NOT faked here: the actual
// D: drive (CreateDirectoryA / GetFileAttributesA / the write probe are
// Windows-only). What this file proves, with the real code:
//   * the D: games root is the Development Files path Greenhouse uses
//     (D:\DevelopmentFiles\TiramisuGames), with a sibling staging folder
//     (D:\DevelopmentFiles\TiramisuIncoming) for large transfers;
//   * pick_games_root prefers D: when the user wants it and the probe
//     found it writable, and falls back to the LocalState games root
//     when the setting is off, the probe failed, or the D: path is empty;
//   * under_dev_drive recognises paths under the D: games root (including
//     mixed case and forward-slash spellings) and rejects everything else
//     (including a lookalike prefix);
//   * dev_drive_available() is false off Windows (no D: drive there --
//     and the probe must never create a "D:..." directory on Linux);
//   * the dev_drive_games setting defaults to on and round-trips through
//     settings.ini (on, off, and unknown keys ignored).
#include "../src/host/dev_drive.h"
#include "../src/host/settings.h"

#include <cstdio>
#include <string>

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg)                                    \
  do {                                                      \
    if (cond) {                                             \
      ++g_pass;                                             \
      printf("  ok: %s\n", (msg));                          \
    } else {                                                \
      ++g_fail;                                             \
      printf("  FAIL: %s (line %d)\n", (msg), __LINE__);    \
    }                                                       \
  } while (0)

using longan::dev_drive_available;
using longan::dev_drive_games_dir;
using longan::dev_drive_incoming_dir;
using longan::pick_games_root;
using longan::under_dev_drive;

int main() {
  const std::string dev = dev_drive_games_dir();
  const std::string local = "U:\\Users\\UserMgr0\\AppData\\Local\\Packages\\Xan.Tiramisu_x81jywntpvgne\\LocalState\\games";

  CHECK(dev == "D:\\DevelopmentFiles\\TiramisuGames",
        "D: games root is D:\\DevelopmentFiles\\TiramisuGames");
  CHECK(dev.rfind("D:", 0) == 0, "D: games root is on the D: drive");
  CHECK(dev.find("DevelopmentFiles") != std::string::npos,
        "D: games root is under Development Files (Device Portal serves it)");
  CHECK(dev_drive_incoming_dir() == "D:\\DevelopmentFiles\\TiramisuIncoming",
        "D: staging root is a sibling of the games root");
  CHECK(!under_dev_drive(dev_drive_incoming_dir()),
        "staging folder is outside the games root");

  CHECK(pick_games_root(true, true, dev, local) == dev,
        "D: wanted + available -> install root is D:");
  CHECK(pick_games_root(false, true, dev, local) == local,
        "D: opted out -> install root stays on U:");
  CHECK(pick_games_root(true, false, dev, local) == local,
        "D: wanted but probe failed -> install root falls back to U:");
  CHECK(pick_games_root(true, true, "", local) == local,
        "D: wanted + available but empty path -> falls back to U:");
  CHECK(pick_games_root(false, false, "", local) == local,
        "everything off/empty -> install root is U:");

  CHECK(under_dev_drive(dev + "\\Celeste"),
        "game under D: games root is recognised");
  CHECK(under_dev_drive(dev + "/Celeste"),
        "forward-slash child path is recognised");
  CHECK(under_dev_drive("d:\\developmentfiles\\tiramisugames\\Celeste"),
        "lower-case Windows path is recognised (case-insensitive)");
  CHECK(under_dev_drive("D:/DevelopmentFiles/TiramisuGames/Celeste"),
        "forward-slash Windows path is recognised");
  CHECK(under_dev_drive(dev + "\\"),
        "D: games root with a trailing separator is recognised");
  CHECK(under_dev_drive(dev), "the D: games root itself is recognised");
  CHECK(!under_dev_drive(local), "U: games root is not under D:");
  CHECK(!under_dev_drive("D:\\DevelopmentFiles\\Other"),
        "sibling folder under Development Files is not the games root");
  CHECK(!under_dev_drive("D:\\DevelopmentFiles\\TiramisuGames2"),
        "lookalike prefix (TiramisuGames2) is not the games root");
  CHECK(!under_dev_drive(""), "empty path is not under D:");

#ifndef _WIN32
  CHECK(!dev_drive_available(),
        "dev_drive_available() is false off Windows (no D: drive)");
#endif

  // Settings: dev_drive_games defaults on and round-trips through the ini.
  {
    longan::host_settings s;
    CHECK(s.dev_drive_games, "dev_drive_games defaults to on");
    s.dev_drive_games = false;
    const std::string ini = s.to_ini();
    CHECK(ini.find("dev_drive_games=0") != std::string::npos,
          "dev_drive_games=0 is written to settings.ini");
    longan::host_settings s2;
    s2.apply_ini(ini);
    CHECK(!s2.dev_drive_games, "dev_drive_games=0 reads back as off");
    longan::host_settings s3;
    s3.apply_ini("dev_drive_games=1\n");
    CHECK(s3.dev_drive_games, "dev_drive_games=1 reads back as on");
    longan::host_settings s4;
    s4.apply_ini("dev_drive_games=bogus\n");
    CHECK(!s4.dev_drive_games,
          "dev_drive_games=bogus reads back as off (not '1'/'true')");
  }

  printf("test_dev_drive: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
