// tiramisu/tests/test_fmod_event.cpp
// TDD-ish unit test for the fmod_event64.dll bridge: a real EventSystem is
// created/inited, a synthetic FEV is loaded (string-indexed), an event is
// looked up by full/tail name, started/stopped, and its channel control
// (volume/pitch/mute/pause/state/properties/info) is exercised. Parameter
// lookups are named-missing (FEV parameter tables are not indexed) and
// getChannelGroup is a named NULL gap — both asserted so they cannot silently
// become something else later.
#include <cstdio>
#include <cstring>
#include <string>
#include <unistd.h>

// Include the implementation so the anonymous-namespace helpers are visible
// to the test without adding a test-only export to the bridge.
#include "../src/trt/bridge_fmod_event.cpp"

static int g_fail = 0;
#define CHECK(cond)                                                          \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);             \
      g_fail++;                                                              \
    }                                                                        \
  } while (0)

static bool write_file(const char* path, const char* data, size_t len) {
  FILE* f = std::fopen(path, "wb");
  if (!f) return false;
  size_t n = std::fwrite(data, 1, len, f);
  std::fclose(f);
  return n == len;
}

int main() {
  const char* fev = "/tmp/tiramisu_fmod_test.fev";
  // A realistic-ish FEV blob: printable strings including two event paths.
  // Build the blob with explicit NUL terminators: hex escapes adjacent to
  // literal letters can swallow digits and silently truncate the file.
  std::string blob;
  auto add = [&](const char* s) { blob += s; blob += '\0'; };
  add("FEV\x1e");
  add("TestProj");
  add("MyGroup");
  add("TestProj/MyGroup/MyEvent");
  add("TestProj/MyGroup/OtherEvent");
  add("SomeBank");
  add("fsb/mybank.fsb");
  CHECK(write_file(fev, blob.data(), blob.size()));

  void* sys = nullptr;
  CHECK(fe_Create(&sys) == FE_OK && sys != nullptr);
  CHECK(fe_init(sys, 32, 0, nullptr, 0) == FE_OK);

  void* project = nullptr;
  CHECK(fe_load(sys, fev, nullptr, &project) == FE_OK && project != nullptr);

  int nproj = 0;
  CHECK(fe_getNumProjects(sys, &nproj) == FE_OK && nproj == 1);

  void* proj2 = nullptr;
  // The bridge does not parse the FEV's internal project name, so look the
  // project up by the load path / by index (both are real lookups).
  CHECK(fe_getProject(sys, fev, &proj2) == FE_OK && proj2 == project);
  CHECK(fe_getProjectByIndex(sys, 0, &proj2) == FE_OK && proj2 == project);

  void* ev = nullptr;
  CHECK(fe_getEvent(sys, "TestProj/MyGroup/MyEvent", 0, &ev) == FE_OK && ev != nullptr);
  // Tail/name-only lookup must also resolve.
  void* ev2 = nullptr;
  CHECK(fe_getEvent(sys, "MyEvent", 0, &ev2) == FE_OK && ev2 == ev);
  // Missing name is a named NOTFOUND, not a silent null.
  void* ev3 = nullptr;
  CHECK(fe_getEvent(sys, "NoSuchEvent", 0, &ev3) == FE_ERR_EVENT_NOTFOUND);

  int state = 0;
  CHECK(fe_event_getState(ev, &state) == FE_OK);
  CHECK((state & ST_READY) != 0);

  CHECK(fe_event_start(ev) == FE_OK);
  CHECK(fe_event_getState(ev, &state) == FE_OK);
  CHECK((state & ST_PLAYING) != 0 && (state & ST_CHANNELSACTIVE) != 0);

  float vol = -1.f;
  CHECK(fe_event_getProperty(ev, "Volume", &vol, 0) == FE_OK);
  CHECK(vol == 1.f);
  CHECK(fe_event_setVolume(ev, 0.25f) == FE_OK);
  CHECK(fe_event_getProperty(ev, "Volume", &vol, 0) == FE_OK && vol == 0.25f);

  CHECK(fe_event_setPitch(ev, 12.0f, 2 /*semitones*/) == FE_OK);
  CHECK(fe_event_setMute(ev, 1) == FE_OK);
  int paused = 0;
  CHECK(fe_event_setPaused(ev, 1) == FE_OK);
  CHECK(fe_event_getPaused(ev, &paused) == FE_OK && paused == 1);

  int prop = 0;
  CHECK(fe_event_getProperty(ev, "Mute", &prop, 0) == FE_OK && prop == 1);
  CHECK(fe_event_getProperty(ev, "Paused", &prop, 0) == FE_OK && prop == 1);
  CHECK(fe_event_getPropertyByIndex(ev, 0, &vol, 0) == FE_OK && vol == 0.25f);
  CHECK(fe_event_getPropertyByIndex(ev, 99, &vol, 0) == FE_ERR_EVENT_NOTFOUND);

  int type = 0;
  char* name = nullptr;
  FE_EventInfo info;
  CHECK(fe_event_getInfo(ev, &type, &name, &info) == FE_OK);
  CHECK(name != nullptr && std::strcmp(name, "TestProj/MyGroup/MyEvent") == 0);
  CHECK(info.lengthms == -1);
  std::free(name);

  // Parameters: not indexed -> named NOTFOUND / zero count (no fabrication).
  void* param = nullptr;
  CHECK(fe_event_getParameter(ev, "MyParam", &param) == FE_ERR_EVENT_NOTFOUND);
  int npar = -1;
  CHECK(fe_event_getNumParameters(ev, &npar) == FE_OK && npar == 0);

  // Channel group: named NULL gap.
  void* cg = nullptr;
  CHECK(fe_event_getChannelGroup(ev, &cg) == FE_OK && cg == nullptr);

  // Reverb presets: builtin table, not fabricated per-project.
  FMOD_REVERB_PROPERTIES rp{};
  int ridx = -1;
  CHECK(fe_getReverbPreset(sys, "Hall", &rp, &ridx) == FE_OK && ridx == 0);
  CHECK(rp.reverbtime > 0.f);
  FMOD_REVERB_PROPERTIES rp2{};
  char* pname = nullptr;
  CHECK(fe_getReverbPresetByIndex(sys, 0, &rp2, &pname) == FE_OK);
  CHECK(pname && std::strcmp(pname, "Hall") == 0);
  std::free(pname);

  // System-level accessors.
  void* backing = nullptr;
  CHECK(fe_getSystemObject(sys, &backing) == FE_OK && backing != nullptr);
  CHECK(fe_update(sys) == FE_OK);

  // fmodex64 advanced/device-set members: accept and round-trip.
  CHECK(fe_setSpeakerMode(sys, 3) == FE_OK);
  int smode = 0;
  CHECK(fe_getSpeakerMode(sys, &smode) == FE_OK && smode == 3);
  CHECK(fe_setDSPBufferSize(sys, 1024, 4) == FE_OK);
  int emu = -1;
  CHECK(fe_FS_GetEmulatedChannelsUsed(sys, &emu) == FE_OK && emu == 0);
  CHECK(fe_Debug_SetLevel(3) == FE_OK);

  // Stop returns to READY; unload/release clean up.
  CHECK(fe_event_stop(ev, 0) == FE_OK);
  CHECK(fe_event_getState(ev, &state) == FE_OK && (state & ST_PLAYING) == 0);
  CHECK(fe_unload(sys) == FE_OK);
  CHECK(fe_release(sys) == FE_OK);

  // The registration table itself: 48 event members + 14 fmodex64 extras.
  CHECK(trt_bridge_register_fmod_event() == FE_OK);

  std::remove(fev);
  if (g_fail == 0) std::printf("test_fmod_event: PASS\n");
  else std::printf("test_fmod_event: FAIL (%d)\n", g_fail);
  return g_fail == 0 ? 0 : 1;
}