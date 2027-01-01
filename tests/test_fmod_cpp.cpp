// tiramisu/tests/test_fmod_cpp.cpp
// FMOD Ex C++ mangled-table gate (b14-t8 port): the MSVC-mangled member
// names a game imports from fmodex64.dll must resolve through the module
// table the way the loader resolves them, the wrappers must operate on the
// same handle model as the C API, and the Ex names must NOT leak onto the
// Studio module names (fmodstudio.dll is FMOD::Studio::*, served by
// bridge_fmod_studio). Duplicate System members from the fmod_event branch
// were dropped at port time; resolution here proves the single surviving
// registration still answers.
#include "../src/trt/bridge_fmod.h"
#include "../src/trt/bridge_fmod_event.h"
#include "../src/trt/trt.h"

#include <cstdio>
#include <initializer_list>

static int failures = 0;
static int checks = 0;
#define CHECK(cond, what)                                             \
  do {                                                                \
    ++checks;                                                         \
    if (cond) {                                                       \
      printf("  PASS %s\n", what);                                    \
    } else {                                                          \
      printf("  FAIL %s (%s:%d)\n", what, __FILE__, __LINE__);        \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

static void* resolve(const char* module, const char* symbol) {
  return trt_resolve_export(module, symbol, 0);
}

int main(void) {
  printf("=== test_fmod_cpp: FMOD Ex C++ mangled table ===\n");
  trt_backend be{};
  trt_bridge_boot(&be);
  CHECK(trt_bridge_register_fmod() == 0, "register fmod");
  CHECK(trt_bridge_register_fmod_event() == 0, "register fmod_event");

  // Representative mangled members across the classes, on each Ex/core name.
  static const char* k_members[] = {
      "?init@System@FMOD@@QEAA?AW4FMOD_RESULT@@HIPEAX@Z",
      "?createSound@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEBDIPEAUFMOD_CREATESOUNDEXINFO@@PEAPEAVSound@2@@Z",
      "?playSound@System@FMOD@@QEAA?AW4FMOD_RESULT@@W4FMOD_CHANNELINDEX@@PEAVSound@2@_NPEAPEAVChannel@2@@Z",
      "?update@System@FMOD@@QEAA?AW4FMOD_RESULT@@XZ",
      "?release@System@FMOD@@QEAA?AW4FMOD_RESULT@@XZ",
      "?setSpeakerMode@System@FMOD@@QEAA?AW4FMOD_RESULT@@W4FMOD_SPEAKERMODE@@@Z",
      "?getSpeakerMode@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAW4FMOD_SPEAKERMODE@@@Z",
      "?setDSPBufferSize@System@FMOD@@QEAA?AW4FMOD_RESULT@@IH@Z",
      "?FS_GetEmulatedChannelsUsed@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z",
      "?stop@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@XZ",
      "?setPaused@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@_N@Z",
      "?release@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@XZ",
      "?getLength@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@PEAII@Z",
      "?setVolume@ChannelGroup@FMOD@@QEAA?AW4FMOD_RESULT@@M@Z",
  };
  for (const char* mod : {"fmodex.dll", "fmodex64.dll", "fmod.dll"}) {
    bool all = true;
    for (const char* sym : k_members)
      if (!resolve(mod, sym)) all = false;
    char what[96];
    snprintf(what, sizeof(what), "C++ members resolve on %s", mod);
    CHECK(all, what);
  }

  // No Ex C++ names on the Studio module names; the C table is unchanged.
  bool leaked = false;
  for (const char* sym : k_members)
    if (resolve("fmodstudio.dll", sym) || resolve("fmodstudioL.dll", sym))
      leaked = true;
  CHECK(!leaked, "no Ex C++ names on fmodstudio.dll/fmodstudioL.dll");
  CHECK(resolve("fmodstudio.dll", "FMOD_System_Create") != nullptr,
        "C table still on fmodstudio.dll");
  CHECK(resolve("fmodex64.dll", "FMOD_Debug_SetLevel") != nullptr,
        "FMOD_Debug_SetLevel (fmod_event extra) resolves on fmodex64.dll");

  // Wrappers share the C handle model: create via C, drive via mangled C++.
  void* sys = nullptr;
  CHECK(fmod_System_Create(&sys, 0x00020209u) == 0 && sys != nullptr,
        "FMOD_System_Create -> handle");
  using SysInit = int TRT_GUEST_ABI (*)(void*, int, unsigned, void*);
  using SysSetMode = int TRT_GUEST_ABI (*)(void*, int);
  using SysGetMode = int TRT_GUEST_ABI (*)(void*, int*);
  using SysSetDsp = int TRT_GUEST_ABI (*)(void*, unsigned, int);
  using SysFsUsed = int TRT_GUEST_ABI (*)(void*, int*);
  using SysUpdate = int TRT_GUEST_ABI (*)(void*);
  auto cpp_init = (SysInit)resolve(
      "fmodex64.dll", "?init@System@FMOD@@QEAA?AW4FMOD_RESULT@@HIPEAX@Z");
  auto cpp_set_mode = (SysSetMode)resolve(
      "fmodex64.dll",
      "?setSpeakerMode@System@FMOD@@QEAA?AW4FMOD_RESULT@@W4FMOD_SPEAKERMODE@@@Z");
  auto cpp_get_mode = (SysGetMode)resolve(
      "fmodex64.dll",
      "?getSpeakerMode@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAW4FMOD_SPEAKERMODE@@@Z");
  auto cpp_set_dsp = (SysSetDsp)resolve(
      "fmodex64.dll", "?setDSPBufferSize@System@FMOD@@QEAA?AW4FMOD_RESULT@@IH@Z");
  auto cpp_fs_used = (SysFsUsed)resolve(
      "fmodex64.dll",
      "?FS_GetEmulatedChannelsUsed@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z");
  auto cpp_update = (SysUpdate)resolve(
      "fmodex64.dll", "?update@System@FMOD@@QEAA?AW4FMOD_RESULT@@XZ");
  CHECK(cpp_init && cpp_set_mode && cpp_get_mode && cpp_set_dsp &&
            cpp_fs_used && cpp_update,
        "wrapper pointers resolved");
  if (cpp_init && cpp_set_mode && cpp_get_mode && cpp_set_dsp && cpp_fs_used &&
      cpp_update && sys) {
    CHECK(cpp_init(sys, 64, 0, nullptr) == 0, "System::init via mangled name");
    CHECK(cpp_set_mode(sys, 3) == 0, "System::setSpeakerMode via mangled name");
    int mode = -1;
    CHECK(cpp_get_mode(sys, &mode) == 0 && mode == 3,
          "System::getSpeakerMode round-trips the set value");
    CHECK(cpp_set_dsp(sys, 1024, 4) == 0,
          "System::setDSPBufferSize via mangled name");
    int emu = -1;
    CHECK(cpp_fs_used(sys, &emu) == 0 && emu == 0,
          "System::FS_GetEmulatedChannelsUsed -> 0");
    CHECK(cpp_update(sys) == 0, "System::update via mangled name");
  }
  CHECK(fmod_System_Release(sys) == 0, "FMOD_System_Release");

  printf("test_fmod_cpp: %s (%d checks, %d failures)\n",
         failures == 0 ? "PASS" : "FAIL", checks, failures);
  return failures == 0 ? 0 : 1;
}
