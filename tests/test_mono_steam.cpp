// tiramisu/tests/test_mono_steam.cpp
// Terraria-style Steamworks harness: runs tests/probe_steamworks.cs under
// embedded Mono with CSteamworks mapped to the real mono door
// (third_party/mono-bridges/out/libcsteamworks-real.so). The probe mirrors
// Terraria's RestartAppIfNecessary(105600) -> Init order and checks the
// client/user/apps/utils answers. No Steam client or game files needed.
//
// Usage:
//   test_mono_steam <probe-exe> <libcsteamworks-real.so> <libmono.so>
// Missing inputs => SKIP (exit 0).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "../src/trt/mono_host.h"
#include "../src/trt/trt.h"

namespace {

bool file_exists(const char* path) {
  struct stat st;
  return path && ::stat(path, &st) == 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 4) {
    std::fprintf(stderr,
                 "usage: %s <probe-exe> <libcsteamworks-real.so> "
                 "<libmono.so>\n",
                 argv[0]);
    return 2;
  }
  const char* probe_exe = argv[1];
  const char* steam_so = argv[2];
  const char* libmono = argv[3];

  if (!file_exists(probe_exe)) {
    std::printf("SKIP mono/steam: no probe at %s\n", probe_exe);
    return 0;
  }
  if (!file_exists(steam_so) || !file_exists(libmono)) {
    std::printf("SKIP mono/steam: missing Steam door or libmono\n");
    return 0;
  }

  std::printf("[harness] mono/steam: probe=%s door=%s\n", probe_exe, steam_so);

  trt_mono_dllmap maps[2] = {
      {"CSteamworks", steam_so},
      {"sdkencryptedappticket", steam_so},
  };
  trt_mono_config cfg = {};
  cfg.exe_path = probe_exe;
  cfg.libmono_path = libmono;
  cfg.dllmaps = maps;
  cfg.dllmap_count = 2;
  cfg.domain_name = "tiramisu-mono-steam";

  int exit_code = 0;
  const int rc = trt_mono_run(&cfg, nullptr, 0, &exit_code);
  if (rc == TRT_OK && exit_code == 0) {
    std::printf("PASS mono/steam: probe green\n");
    return 0;
  }
  std::printf(
      "FAIL mono/steam: trt_mono_run rc=%d (%s) probe exit=%d err=%s\n", rc,
      trt_errstr(rc), exit_code, trt_mono_last_error());
  return 1;
}
