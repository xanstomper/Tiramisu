// tiramisu/tests/test_fna_xact.cpp
// Offline XACT harness for Terraria's audio path. Runs
// tests/probe_xact.cs under the embedded Mono host with the FNA
// Microsoft.Xna.Framework.Xact forwarder on the assembly path. The probe
// loads a synthesized XACT engine/wave bank/sound bank and plays a cue.
//
// The FAudio backend is SDL2 on this host; SDL_AUDIODRIVER=dummy lets the
// engine open an output device without a sound card or display. The cue's
// state transitions (playing -> stopped after the wave drains) prove the
// FAudio mixer thread consumed it, not just that the bank parsed.
//
// Usage:
//   test_fna_xact <probe-exe> <fna-out-dir> <libmono.so>
// No game files, no display, no xvfb. Missing inputs => SKIP (exit 0).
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
    std::fprintf(stderr, "usage: %s <probe-exe> <fna-out-dir> <libmono.so>\n",
                 argv[0]);
    return 2;
  }
  const char* probe_exe = argv[1];
  const char* fna_out = argv[2];
  const char* libmono = argv[3];

  if (!file_exists(probe_exe)) {
    std::printf("SKIP fna/xact: no probe at %s\n", probe_exe);
    return 0;
  }
  const std::string core_dll =
      std::string(fna_out) + "/Microsoft.Xna.Framework.dll";
  const std::string xact_dll =
      std::string(fna_out) + "/Microsoft.Xna.Framework.Xact.dll";
  if (!file_exists(core_dll.c_str()) || !file_exists(xact_dll.c_str()) ||
      !file_exists(libmono)) {
    std::printf("FAIL fna/xact: missing FNA core, Xact forwarder or libmono\n");
    return 1;
  }

  // FAudio's SDL2 backend opens an audio device; dummy is silence but the
  // mixer thread and voice callbacks run exactly like a real device.
  ::setenv("SDL_AUDIODRIVER", "dummy", 1);

  std::printf("[harness] fna/xact: probe=%s fna=%s\n", probe_exe, fna_out);

  trt_mono_config cfg = {};
  cfg.exe_path = probe_exe;
  cfg.libmono_path = libmono;
  cfg.assemblies_path = fna_out;
  cfg.fna_platform = "tiramisu";
  cfg.domain_name = "tiramisu-fna-xact";

  int exit_code = 0;
  const int rc = trt_mono_run(&cfg, nullptr, 0, &exit_code);
  if (rc == TRT_OK && exit_code == 0) {
    std::printf("PASS fna/xact: probe green\n");
    return 0;
  }
  std::printf(
      "FAIL fna/xact: trt_mono_run rc=%d (%s) probe exit=%d err=%s\n", rc,
      trt_errstr(rc), exit_code, trt_mono_last_error());
  return 1;
}
