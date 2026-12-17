// tiramisu/tests/test_telemetry.cpp
// Offline checks for opt-in anonymous crash/launch telemetry:
//   - endpoint assembly
//   - hard privacy gate (crash_report=false writes nothing and purges queue)
//   - random UUID v4 anon_id generation & persistence
//   - missing-API census parsing, distinct counts, and 64-name cap
//   - crash & launch JSON v3 shape + 16KB record cap & truncation order
//   - exact console model mapping (one, one_s, one_x, series_s, series_x, unknown)
//   - settings snapshot shape, 512-char cap, and path/name/UI exclusions
//   - crash backtrace format/16-frame cap (crash-only) + session facts
//   - 50-file queue cap (drop oldest) & 20-upload batch + stop-on-failure
//   - host_settings telemetry_prompt_done & dashboard_settings_json round-trip
#include "../src/host/telemetry.h"
#include "../src/host/settings.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

extern "C" void trt_video_set_app_mem_mb(uint64_t mb);

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond, what)                                            \
  do {                                                               \
    ++g_checks;                                                      \
    if (cond) {                                                      \
      printf("PASS %s\n", what);                                     \
    } else {                                                         \
      printf("FAIL %s (%s:%d)\n", what, __FILE__, __LINE__);         \
      ++g_failures;                                                  \
    }                                                                \
  } while (0)

static std::string slurp(const std::string& path) {
  std::string out;
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return out;
  char buf[4096];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
  fclose(f);
  return out;
}

static bool looks_like_uuid_v4(const std::string& u) {
  if (u.size() != 36) return false;
  for (size_t i = 0; i < u.size(); ++i) {
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (u[i] != '-') return false;
    } else {
      const char c = u[i];
      const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
      if (!hex) return false;
    }
  }
  if (u[14] != '4') return false;
  if (u[19] != '8' && u[19] != '9' && u[19] != 'a' && u[19] != 'b') return false;
  return true;
}

static std::string extract_json_string_field(const std::string& json, const char* key) {
  const std::string pat = std::string("\"") + key + "\":\"";
  const size_t pos = json.find(pat);
  if (pos == std::string::npos) return {};
  size_t i = pos + pat.size();
  std::string out;
  while (i < json.size() && json[i] != '"') {
    if (json[i] == '\\' && i + 1 < json.size()) ++i;
    out.push_back(json[i++]);
  }
  return out;
}

int main() {
  char root_tmpl[] = "/tmp/tstelem_test_XXXXXX";
  CHECK(mkdtemp(root_tmpl) != nullptr, "temp LocalState created");
  const std::string local_state = root_tmpl;

  // 1. Endpoint assembly
  {
    const std::string ep = longan::telemetry_endpoint_url();
    CHECK(ep.rfind("https://zynema.org/x/", 0) == 0 && ep.size() == 45,
          "endpoint URL assembled");
  }

  // 2. Hard privacy gate when opted_in == false
  {
    CHECK(longan::telemetry_get_or_create_anon_id(local_state, false).empty(),
          "anon_id not generated when opted out");
    CHECK(slurp(longan::telemetry_anon_id_path(local_state)).empty(),
          "anon_id.txt does not exist when opted out");

    longan::telemetry_crash_input ci;
    ci.game = "DemoGame";
    ci.exe = "demo.exe";
    ci.fault_code = 0xc0000005u;
    ci.fault_module = "[GUEST] demo.exe";
    ci.fault_offset = "0x1234";
    CHECK(!longan::telemetry_record_crash(local_state, false, ci),
          "crash record refused when opted out");

    longan::telemetry_launch_input li;
    li.game = "DemoGame";
    li.exe = "demo.exe";
    li.phase = longan::launch_phase::native_entry;
    li.outcome = longan::launch_outcome::guest_exit;
    li.code = 0;
    CHECK(!longan::telemetry_record_launch(local_state, false, li),
          "launch record refused when opted out");
    CHECK(longan::telemetry_queue_count(local_state) == 0,
          "queue stays empty when opted out");
  }

  // 3. Random UUID v4 anon_id persistence
  const std::string uuid1 = longan::telemetry_get_or_create_anon_id(local_state, true);
  const std::string uuid2 = longan::telemetry_get_or_create_anon_id(local_state, true);
  CHECK(looks_like_uuid_v4(uuid1), "anon_id is a valid UUID v4");
  CHECK(uuid1 == uuid2, "anon_id persists across calls");

  // 4. Missing-API census + 64-entry cap + frequency ordering
  {
    longan::telemetry_begin_session("C:\\games\\MyGame", "Binaries\\Win64\\MyGame.exe");
    CHECK(longan::telemetry_session_game() == "MyGame", "session game leaf extracted");
    CHECK(longan::telemetry_session_exe() == "MyGame.exe", "session exe leaf extracted");
    CHECK(longan::telemetry_session_launches() == 1, "session_launches increments");

    longan::telemetry_observe_log("[tid=1] unrelated log line");
    longan::telemetry_observe_log(
        "[tid=2] trt: STUB advapi32.dll!RegOpenKeyExW called (unimplemented) -> ret=0x0");
    longan::telemetry_observe_log(
        "[tid=2] trt: STUB advapi32.dll!RegOpenKeyExW called (unimplemented) -> ret=0x0");
    longan::telemetry_observe_log(
        "[tid=3] d3d9: device slot 9 (GetCreationParameters) called (unimplemented)");
    longan::telemetry_observe_log(
        "[tid=3] d3d8: device slot 41 (GetViewport) called (unimplemented)");
    longan::telemetry_observe_log(
        "[tid=4] d3d12: ID3D12Device5::CreateStateObject -> E_NOTIMPL (unimplemented)");
    longan::telemetry_observe_log(
        "[tid=5] dsound: DuplicateSoundBuffer (unimplemented)");
    longan::telemetry_observe_log(
        "[tid=5] xaudio2: xv_GetEffectParameters called (unimplemented)");
    longan::telemetry_observe_log(
        "[tid=5] dsound: dsb_SetFX called (unimplemented)");
    longan::telemetry_observe_log(
        "[tid=5] winmm: midiInOpen called (unimplemented)");

    const auto initial_apis = longan::telemetry_session_missing_apis();
    bool saw_d3d8 = false, saw_d3d9 = false, saw_d3d12 = false, saw_dsound = false;
    bool saw_xa2 = false, saw_dsfx = false, saw_midi_in = false;
    for (const auto& hit : initial_apis) {
      if (hit.name == "d3d8:GetViewport") saw_d3d8 = true;
      if (hit.name == "d3d9:GetCreationParameters") saw_d3d9 = true;
      if (hit.name == "ID3D12Device5::CreateStateObject") saw_d3d12 = true;
      if (hit.name == "dsound:DuplicateSoundBuffer") saw_dsound = true;
      if (hit.name == "xaudio2:xv_GetEffectParameters") saw_xa2 = true;
      if (hit.name == "dsound:dsb_SetFX") saw_dsfx = true;
      if (hit.name == "winmm:midiInOpen") saw_midi_in = true;
    }
    CHECK(saw_d3d8 && saw_d3d9 && saw_d3d12 && saw_dsound &&
              saw_xa2 && saw_dsfx && saw_midi_in,
          "census captures d3d8, d3d9, d3d12, dsound, xaudio2, and winmm unimplemented hits");

    for (int i = 0; i < 70; ++i) {
      char buf[160];
      snprintf(buf, sizeof(buf),
               "[tid=9] d3d9: device slot %d (Api_%02d) called (unimplemented)",
               i, i);
      longan::telemetry_observe_log(buf);
    }

    const auto apis = longan::telemetry_session_missing_apis();
    CHECK(apis.size() == 64, "missing_apis census capped at 64");
    CHECK(!apis.empty() && apis[0].name == "advapi32.dll!RegOpenKeyExW" && apis[0].count == 2,
          "most frequent missing API ranked first with count");
  }

  // 5. Crash & launch record JSON v3 shape, session facts, and crash-only backtrace
  {
    trt_video_set_app_mem_mb(1536);
    longan::telemetry_begin_session("CoolGame", "cool.exe");
    longan::telemetry_set_session_engine("Unity (IL2CPP)");
    longan::telemetry_observe_log(
        "[tid=1] d3d9: device slot 118 (CreateQuery) called (unimplemented)");

    longan::telemetry_crash_input ci;
    ci.fault_code = 0xc0000005u;
    ci.fault_module = "[GUEST] GameAssembly.dll";
    ci.fault_offset = "0x1a2b3";
    ci.app_version = "0.2.6.1";
    ci.phase = longan::launch_phase::native_entry;
    ci.console_family = "series_x";
    ci.os_build = 26100;
    ci.session_secs = 19;
    ci.ts = 1796242927;
    ci.backtrace.push_back("C:\\Games\\CoolGame\\GameAssembly.dll+0x1a2b3");
    ci.backtrace.push_back("UnityPlayer.dll+0x4400");
    for (int f = 2; f < 20; ++f) {
      ci.backtrace.push_back("frame_" + std::to_string(f) + ".dll+0x100");
    }
    CHECK(longan::telemetry_record_crash(local_state, true, ci), "crash record queued");

    longan::telemetry_launch_input li;
    li.phase = longan::launch_phase::native_entry;
    li.outcome = longan::launch_outcome::guest_exit;
    li.code = 42;
    li.app_version = "0.2.6.1";
    li.console_family = "series_s";
    li.os_build = 26100;
    li.ts = 1796242928;
    CHECK(longan::telemetry_record_launch(local_state, true, li), "launch record queued");

    const auto files = longan::telemetry_queue_files(local_state);
    CHECK(files.size() == 2, "two records queued");
    const std::string crash_json = slurp(files[0]);
    const std::string launch_json = slurp(files[1]);
    CHECK(crash_json.find("\"v\":3") != std::string::npos &&
              crash_json.find("\"kind\":\"crash\"") != std::string::npos &&
              crash_json.find("\"anon_id\":\"" + uuid1 + "\"") != std::string::npos &&
              crash_json.find("\"console\":\"series_x\"") != std::string::npos &&
              crash_json.find("\"os_build\":26100") != std::string::npos &&
              crash_json.find("\"game\":\"CoolGame\"") != std::string::npos &&
              crash_json.find("\"exe\":\"cool.exe\"") != std::string::npos &&
              crash_json.find("\"engine\":\"Unity (IL2CPP)\"") != std::string::npos &&
              crash_json.find("\"session_secs\":19") != std::string::npos &&
              crash_json.find("\"app_mem_mb\":1536") != std::string::npos &&
              crash_json.find("\"settings\":\"default_input=") != std::string::npos &&
              crash_json.find("\"fault_code\":\"0xc0000005\"") != std::string::npos &&
              crash_json.find("\"fault_module\":\"[GUEST] GameAssembly.dll\"") != std::string::npos &&
              crash_json.find("\"phase\":\"native_entry\"") != std::string::npos &&
              crash_json.find("\"fault_offset\":\"0x1a2b3\"") != std::string::npos &&
              crash_json.find("\"missing_apis\":[\"d3d9:CreateQuery\"]") != std::string::npos &&
              crash_json.find("\"missing_imports\":[") != std::string::npos &&
              crash_json.find("\"failed_loads\":[") != std::string::npos &&
              crash_json.find("\"gfx_errors\":[") != std::string::npos &&
              crash_json.find("\"backtrace\":[\"GameAssembly.dll+0x1a2b3\",\"UnityPlayer.dll+0x4400\"") != std::string::npos &&
              crash_json.find("frame_15.dll+0x100") != std::string::npos &&
              crash_json.find("frame_16.dll+0x100") == std::string::npos &&
              crash_json.find("C:\\\\Games") == std::string::npos &&
              crash_json.find("\"session_launches\":2") != std::string::npos &&
              crash_json.find("\"ts\":1796242927") != std::string::npos,
          "crash JSON carries all expected v3 fields, session facts, and 16-frame sanitized backtrace");
    CHECK(launch_json.find("\"v\":3") != std::string::npos &&
              launch_json.find("\"kind\":\"launch\"") != std::string::npos &&
              launch_json.find("\"engine\":\"Unity (IL2CPP)\"") != std::string::npos &&
              launch_json.find("\"session_secs\":0") != std::string::npos &&
              launch_json.find("\"app_mem_mb\":1536") != std::string::npos &&
              launch_json.find("\"settings\":\"default_input=") != std::string::npos &&
              launch_json.find("\"phase\":\"native_entry\"") != std::string::npos &&
              launch_json.find("\"outcome\":\"guest_exit\"") != std::string::npos &&
              launch_json.find("\"code\":42") != std::string::npos &&
              launch_json.find("\"console\":\"series_s\"") != std::string::npos &&
              launch_json.find("\"missing_apis\":[\"d3d9:CreateQuery\"]") != std::string::npos &&
              launch_json.find("\"missing_imports\":[") != std::string::npos &&
              launch_json.find("\"failed_loads\":[") != std::string::npos &&
              launch_json.find("\"gfx_errors\":[") != std::string::npos &&
              launch_json.find("\"backtrace\"") == std::string::npos,
          "launch JSON carries all expected v3 fields and omits backtrace");

    // Opt-out purge deletes previously queued records!
    CHECK(longan::telemetry_record_launch(local_state, false, li) == false,
          "recording while opted out returns false");
    CHECK(longan::telemetry_queue_count(local_state) == 0,
          "opt-out hard gate purges previously queued records");
    trt_video_set_app_mem_mb(0);
  }

  // 5b. Loader import gaps (NAMED GAP / SYNTH / FAIL IMPORT / DELAY / GetProcAddress),
  //     failed_loads, gfx_errors dedup/counting, and caps (48/16/24)
  {
    longan::telemetry_begin_session("RichFailGame", "rich.exe");
    longan::telemetry_observe_log(
        "trt: PE32 import ddraw.dll!DirectDrawCreate is a NAMED GAP (bound to a 0-returning stub)");
    longan::telemetry_observe_log(
        "trt: PE32 import ddraw.dll!DirectDrawCreate is a NAMED GAP (bound to a 0-returning stub)");
    longan::telemetry_observe_log(
        "trt: PE32 DELAY import ole32.dll!CoCreateInstanceEx is a NAMED GAP (stubbed)");
    longan::telemetry_observe_log(
        "[tid=2] x86: GetProcAddress(winmm.dll!timeBeginPeriod) -> 0 (NAMED GAP: no bridge for this symbol)");
    longan::telemetry_observe_log(
        "[tid=3] trt: [AUTONOMOUS SYNTHESIS] synthesized dynamic API foo.dll!BarFunc (inferred ret=0x1)");
    longan::telemetry_observe_log(
        "trt: FAIL IMPORT (unresolvable symbol): baz.dll!MissingFn");
    longan::telemetry_observe_log(
        "trt: FAIL IMPORT (unresolvable symbol): import dir out of image");
    longan::telemetry_observe_log(
        "[tid=4] trt: DELAY d3dcompiler_47.dll!D3DCompile -> fail-visible thunk (default ret=0x0)");
    longan::telemetry_observe_log(
        "[tid=4] trt: unresolved cyclic DLL import: cyc.dll!Init");
    longan::telemetry_observe_log(
        "[tid=5] kernel32: GetProcAddress(kernel32.dll!OptApi) -> NULL");

    const auto imps = longan::telemetry_session_missing_imports();
    CHECK(imps.size() == 8 &&
              imps[0] == "ddraw.dll!DirectDrawCreate" &&
              imps[1] == "ole32.dll!CoCreateInstanceEx" &&
              imps[2] == "winmm.dll!timeBeginPeriod" &&
              imps[3] == "foo.dll!BarFunc" &&
              imps[4] == "baz.dll!MissingFn" &&
              imps[5] == "d3dcompiler_47.dll!D3DCompile" &&
              imps[6] == "cyc.dll!Init" &&
              imps[7] == "kernel32.dll!OptApi",
          "missing_imports parses and dedups NAMED GAP, SYNTH, FAIL IMPORT, DELAY, cyclic, and GetProcAddress");

    longan::telemetry_observe_log("[tid=1] trt: cannot read C:\\Games\\Demo\\physx.dll");
    longan::telemetry_observe_log("[tid=1] trt: cannot read /tmp/Demo/physx.dll");
    longan::telemetry_observe_log(
        "[tid=1] trt: guest image broken.dll failed to map (IMPORT (unresolvable symbol))");
    longan::telemetry_observe_log(
        "[tid=2] modtrace: LoadLibraryW -> \"D:\\Bin\\steam_api_ext.dll\" handle=NULL");
    longan::telemetry_observe_log(
        "[tid=2] modtrace: LoadLibraryExW -> \"nvngx_dlss.dll\" flags=0x0 handle=NULL");
    longan::telemetry_observe_log(
        "[tid=2] modtrace: LoadLibraryW -> \"ok.dll\" handle=0x1234");
    longan::telemetry_observe_log(
        "[tid=2] modtrace: LoadLibraryW -> \"(null)\" handle=NULL");
    longan::telemetry_observe_log(
        "[tid=2] x86: LoadLibrary(\"legacy32.dll\") -> handle 0x00000000 (32-bit dynamic)");

    const auto loads = longan::telemetry_session_failed_loads();
    CHECK(loads.size() == 5 &&
              loads[0] == "physx.dll" &&
              loads[1] == "broken.dll" &&
              loads[2] == "steam_api_ext.dll" &&
              loads[3] == "nvngx_dlss.dll" &&
              loads[4] == "legacy32.dll",
          "failed_loads parses and dedups DLL load failures");

    trt_telemetry_gfx_error("device_removed=0x887A0005");
    trt_telemetry_gfx_error("device_removed=0x887A0005");
    trt_telemetry_gfx_error("d3d11_createdevice=0x887A0004");
    for (int i = 0; i < 7; ++i) trt_telemetry_gfx_shader_fail();
    const auto gfx = longan::telemetry_session_gfx_errors();
    CHECK(gfx.size() == 3 &&
              gfx[0] == "device_removed=0x887A0005" &&
              gfx[1] == "d3d11_createdevice=0x887A0004" &&
              gfx[2] == "shader_fail x7",
          "gfx_errors dedups device_removed/createdevice and counts shader_fail x7");

    longan::telemetry_crash_input rci;
    rci.fault_code = 0xc0000005u;
    rci.fault_module = "[GUEST] rich.exe";
    rci.fault_offset = "0x10";
    rci.ts = 1796242930;
    CHECK(longan::telemetry_record_crash(local_state, true, rci),
          "rich crash record queued");
    longan::telemetry_launch_input rli;
    rli.phase = longan::launch_phase::native_entry;
    rli.outcome = longan::launch_outcome::guest_fault;
    rli.code = 0xc0000005u;
    rli.ts = 1796242931;
    CHECK(longan::telemetry_record_launch(local_state, true, rli),
          "rich launch record queued");

    const auto rfiles = longan::telemetry_queue_files(local_state);
    CHECK(rfiles.size() == 2, "two rich records queued");
    const std::string rcrash = slurp(rfiles[0]);
    const std::string rlaunch = slurp(rfiles[1]);
    CHECK(rcrash.find("\"missing_imports\":[\"ddraw.dll!DirectDrawCreate\"") != std::string::npos &&
              rcrash.find("\"failed_loads\":[\"physx.dll\"") != std::string::npos &&
              rcrash.find("\"gfx_errors\":[\"device_removed=0x887A0005\",\"d3d11_createdevice=0x887A0004\",\"shader_fail x7\"]") != std::string::npos &&
              rlaunch.find("\"missing_imports\":[\"ddraw.dll!DirectDrawCreate\"") != std::string::npos &&
              rlaunch.find("\"failed_loads\":[\"physx.dll\"") != std::string::npos &&
              rlaunch.find("\"gfx_errors\":[\"device_removed=0x887A0005\",\"d3d11_createdevice=0x887A0004\",\"shader_fail x7\"]") != std::string::npos,
          "both crash and launch records carry missing_imports, failed_loads, and gfx_errors");
    longan::telemetry_purge_queue(local_state);

    // Caps: 48 missing_imports, 16 failed_loads, 24 gfx_errors
    longan::telemetry_begin_session("CapGame", "cap.exe");
    for (int i = 0; i < 60; ++i) {
      longan::telemetry_record_missing_import("m.dll!Fn_" + std::to_string(i));
    }
    for (int i = 0; i < 25; ++i) {
      longan::telemetry_record_failed_load("lib_" + std::to_string(i) + ".dll");
    }
    for (int i = 0; i < 30; ++i) {
      char code[48];
      snprintf(code, sizeof(code), "device_removed=0x887A00%02X", i);
      longan::telemetry_record_gfx_error(code);
    }
    CHECK(longan::telemetry_session_missing_imports().size() == 48 &&
              longan::telemetry_session_failed_loads().size() == 16 &&
              longan::telemetry_session_gfx_errors().size() == 24,
          "caps enforced: 48 missing_imports, 16 failed_loads, 24 gfx_errors");
  }

  // Recovered host faults in the mapping and PE32 entry wrappers keep a
  // module-relative signature in the existing launch record.
  {
    longan::telemetry_launch_input li;
    li.phase = longan::launch_phase::x86_execution;
    li.outcome = longan::launch_outcome::host_fault;
    li.code = 0xc0000005;
    li.fault_module = "C:\\private\\tiramisu.exe";
    li.fault_offset = "0x4321";
    CHECK(longan::telemetry_record_launch(local_state, true, li), "host fault queued");
    const auto files = longan::telemetry_queue_files(local_state);
    const std::string json = files.empty() ? "" : slurp(files.back());
    CHECK(json.find("\"fault_module\":\"tiramisu.exe\"") != std::string::npos &&
          json.find("\"fault_offset\":\"0x4321\"") != std::string::npos &&
          json.find("private") == std::string::npos, "host fault uses a module-relative signature");
    longan::telemetry_purge_queue(local_state);
  }

  // 6. 16KB record truncation order: missing_apis first, then failed_loads, then backtrace;
  //    preserve missing_imports, gfx_errors, settings, and scalar fields
  {
    // 6a. missing_apis truncated first while failed_loads, missing_imports, gfx_errors stay intact
    longan::telemetry_begin_session("BigCensusGame", "big.exe");
    for (int i = 0; i < 64; ++i) {
      std::string long_api = "VeryLongBridgeModuleName_" + std::to_string(i) + "_";
      long_api.append(120, 'X');
      longan::telemetry_record_missing_api(long_api);
    }
    for (int i = 0; i < 16; ++i) {
      std::string long_dll = "FailedDll_" + std::to_string(i) + "_";
      long_dll.append(110, 'D');
      long_dll += ".dll";
      longan::telemetry_record_failed_load(long_dll);
    }
    for (int i = 0; i < 40; ++i) {
      std::string long_imp = "imp_" + std::to_string(i) + "_";
      long_imp.append(120, 'I');
      long_imp += ".dll!Fn";
      longan::telemetry_record_missing_import(long_imp);
    }
    trt_telemetry_gfx_error("device_removed=0x887A0005");
    trt_telemetry_gfx_shader_fail();
    longan::telemetry_launch_input li;
    li.phase = longan::launch_phase::native_sealing;
    li.outcome = longan::launch_outcome::returned;
    li.code = 0;
    CHECK(longan::telemetry_record_launch(local_state, true, li),
          "oversized census record truncated and queued (6a)");
    auto files = longan::telemetry_queue_files(local_state);
    std::string body = files.empty() ? std::string() : slurp(files.back());
    CHECK(!body.empty() && body.size() <= longan::k_telemetry_max_record_bytes &&
              body.back() == '}' &&
              body.find("VeryLongBridgeModuleName_63_") == std::string::npos &&
              body.find("FailedDll_15_") != std::string::npos &&
              body.find("imp_39_") != std::string::npos &&
              body.find("\"gfx_errors\":[\"device_removed=0x887A0005\",\"shader_fail x1\"]") != std::string::npos,
          "truncation 6a drops missing_apis first while keeping failed_loads, missing_imports, gfx_errors");
    longan::telemetry_purge_queue(local_state);

    // 6b. When still > 16KB after dropping all missing_apis, failed_loads is truncated next
    //     while missing_imports and gfx_errors are preserved.
    longan::telemetry_begin_session("BigCensusGame2", "big2.exe");
    for (int i = 0; i < 10; ++i) {
      longan::telemetry_record_missing_api("Api_" + std::to_string(i) + "_" + std::string(120, 'A'));
    }
    for (int i = 0; i < 16; ++i) {
      std::string long_dll = "FailedDll2_" + std::to_string(i) + "_";
      long_dll.append(120, 'D');
      long_dll += ".dll";
      longan::telemetry_record_failed_load(long_dll);
    }
    for (int i = 0; i < 48; ++i) {
      std::string long_imp = "imp2_" + std::to_string(i) + "_";
      long_imp.append(100, '\\');
      long_imp.append(40, 'I');
      long_imp += ".dll!Fn";
      longan::telemetry_record_missing_import(long_imp);
    }
    for (int i = 0; i < 20; ++i) {
      std::string g = "gfx_" + std::to_string(i) + "_" + std::string(120, 'G');
      longan::telemetry_record_gfx_error(g);
    }
    CHECK(longan::telemetry_record_launch(local_state, true, li),
          "oversized census record truncated and queued (6b)");
    files = longan::telemetry_queue_files(local_state);
    body = files.empty() ? std::string() : slurp(files.back());
    CHECK(!body.empty() && body.size() <= longan::k_telemetry_max_record_bytes &&
              body.back() == '}' &&
              body.find("\"missing_apis\":[]") != std::string::npos &&
              body.find("FailedDll2_15_") == std::string::npos &&
              body.find("imp2_47_") != std::string::npos &&
              body.find("gfx_19_") != std::string::npos,
          "truncation 6b drops all missing_apis then truncates failed_loads while preserving missing_imports and gfx_errors");
    longan::telemetry_purge_queue(local_state);

    // 6c. Crash record: missing_apis -> failed_loads -> backtrace truncation order,
    //     preserving missing_imports, gfx_errors, settings, and scalar fields.
    longan::telemetry_begin_session("BigCrashGame", "bigcrash.exe");
    longan::telemetry_set_session_engine("universal");
    for (int i = 0; i < 30; ++i) {
      longan::telemetry_record_missing_api("CrashApi_" + std::to_string(i) + "_" + std::string(120, 'A'));
    }
    for (int i = 0; i < 16; ++i) {
      longan::telemetry_record_failed_load("CrashDll_" + std::to_string(i) + "_" + std::string(120, 'D') + ".dll");
    }
    for (int i = 0; i < 48; ++i) {
      std::string imp = "cimp_" + std::to_string(i) + "_";
      imp.append(75, '\\');
      imp += ".dll!Fn";
      longan::telemetry_record_missing_import(imp);
    }
    for (int i = 0; i < 24; ++i) {
      std::string gfx = "cgfx_" + std::to_string(i) + "_";
      gfx.append(75, '\\');
      longan::telemetry_record_gfx_error(gfx);
    }
    longan::telemetry_crash_input cci;
    cci.fault_code = 0xc0000005u;
    cci.fault_module = "[GUEST] bigcrash.exe";
    cci.fault_offset = "0x4444";
    cci.session_secs = 77;
    cci.app_mem_mb = 2048;
    for (int i = 0; i < 16; ++i) {
      std::string bt = "BtMod_" + std::to_string(i) + "_";
      bt.append(130, '"');
      bt += ".dll+0x1234";
      cci.backtrace.push_back(bt);
    }
    CHECK(longan::telemetry_record_crash(local_state, true, cci),
          "oversized crash record truncated and queued (6c)");
    files = longan::telemetry_queue_files(local_state);
    body = files.empty() ? std::string() : slurp(files.back());
    CHECK(!body.empty() && body.size() <= longan::k_telemetry_max_record_bytes &&
              body.back() == '}' &&
              body.find("\"missing_apis\":[]") != std::string::npos &&
              body.find("\"failed_loads\":[]") != std::string::npos &&
              body.find("BtMod_0_") != std::string::npos &&
              body.find("BtMod_15_") == std::string::npos &&
              body.find("cimp_47_") != std::string::npos &&
              body.find("cgfx_23_") != std::string::npos &&
              body.find("\"engine\":\"universal\"") != std::string::npos &&
              body.find("\"session_secs\":77") != std::string::npos &&
              body.find("\"app_mem_mb\":2048") != std::string::npos &&
              body.find("\"settings\":\"default_input=") != std::string::npos,
          "truncation 6c drops missing_apis, then failed_loads, then backtrace while preserving missing_imports, gfx_errors, settings, and scalars");
    longan::telemetry_purge_queue(local_state);
  }

  // 7. Queue max 50 files (drop oldest) & upload max 20 + stop on failure
  {
    longan::telemetry_begin_session("QueueGame", "q.exe");
    for (int i = 1; i <= 55; ++i) {
      longan::telemetry_launch_input li;
      li.phase = longan::launch_phase::native_entry;
      li.outcome = longan::launch_outcome::guest_exit;
      li.code = static_cast<uint32_t>(i);
      li.ts = 1700000000 + i;
      longan::telemetry_record_launch(local_state, true, li);
    }
    const auto files = longan::telemetry_queue_files(local_state);
    CHECK(files.size() == 50, "queue capped at 50 files");
    const std::string oldest_kept = slurp(files.front());
    const std::string newest_kept = slurp(files.back());
    CHECK(oldest_kept.find("\"code\":6,") != std::string::npos &&
              newest_kept.find("\"code\":55,") != std::string::npos,
          "oldest 5 dropped, codes 6..55 kept in order");

    // Stop on failure after 2 successes
    int seen = 0;
    const int sent1 = longan::telemetry_flush_queue(
        local_state, true, 20,
        [&](const std::string& url, const std::string& body) {
          ++seen;
          CHECK(!url.empty() && !body.empty(), "post_fn receives url and body");
          return seen <= 2;
        });
    CHECK(sent1 == 2 && longan::telemetry_queue_count(local_state) == 48,
          "upload stops on first failure and deletes only 2xx files");

    // Max 20 uploads per startup
    const int sent2 = longan::telemetry_flush_queue(
        local_state, true, 20,
        [](const std::string&, const std::string&) { return true; });
    CHECK(sent2 == 20 && longan::telemetry_queue_count(local_state) == 28,
          "upload caps at 20 per startup");

    // Flushing when opted out purges remaining 28 without sending
    int sent_when_off = 0;
    const int flushed_off = longan::telemetry_flush_queue(
        local_state, false, 20,
        [&](const std::string&, const std::string&) {
          ++sent_when_off;
          return true;
        });
    CHECK(flushed_off == 0 && sent_when_off == 0 &&
              longan::telemetry_queue_count(local_state) == 0,
          "flush when opted out sends nothing and purges queue");
  }

  // 8. Exact console model mapping + settings snapshot/cap/exclusions + dashboard JSON round-trip
  {
    CHECK(std::string(longan::telemetry_console_family(longan::xbox_console_generation::xbox_one)) == "one",
          "xbox_one maps to one");
    CHECK(std::string(longan::telemetry_console_family(longan::xbox_console_generation::xbox_one_s)) == "one_s",
          "xbox_one_s maps to one_s");
    CHECK(std::string(longan::telemetry_console_family(longan::xbox_console_generation::xbox_one_x)) == "one_x",
          "xbox_one_x maps to one_x");
    CHECK(std::string(longan::telemetry_console_family(longan::xbox_console_generation::xbox_series_s)) == "series_s",
          "xbox_series_s maps to series_s");
    CHECK(std::string(longan::telemetry_console_family(longan::xbox_console_generation::xbox_series_x)) == "series_x",
          "xbox_series_x maps to series_x");
    CHECK(std::string(longan::telemetry_console_family(longan::xbox_console_generation::pc_desktop)) == "unknown",
          "pc_desktop maps to unknown");
    CHECK(std::string(longan::telemetry_console_family(longan::xbox_console_generation::unknown)) == "unknown",
          "unknown maps to unknown");

    // Settings snapshot shape, exclusions, and 512-char cap
    longan::host_settings snap_in;
    snap_in.default_input = "pad2kbm";
    snap_in.mouse_speed = 75;
    snap_in.wheel_speed = 40;
    snap_in.pad_vibration = false;
    snap_in.input_deadzone = 20;
    snap_in.os_major = 10;
    snap_in.os_minor = 0;
    snap_in.os_build = 22621;
    snap_in.win11_personality = true;
    snap_in.write_watch = false;
    snap_in.steam_auth = false;
    snap_in.fsb_decode = true;
    snap_in.mods_enabled = false;
    snap_in.resolution_scale = 125;
    snap_in.frame_rate_cap = 120;
    snap_in.memory_budget_mb = 5120;
    snap_in.deferred_vmem_threshold_mb = 32;
    snap_in.vsync = false;
    snap_in.shader_cache = false;
    snap_in.audio_buffer_ms = 30;
    snap_in.texture_quality = 3;
    // Excluded fields (paths, names, user-identifying, UI/meta)
    snap_in.network_games_root = "\\\\SecretHost\\GamesShare";
    snap_in.mod_path = "C:\\Users\\Alice\\Mods";
    snap_in.mod_profile = "AliceProfile";
    snap_in.launch_args = "--user=Alice --path=C:\\Users\\Alice\\save";
    snap_in.required_services = "custom_priv_svc";
    snap_in.crash_report = true;
    snap_in.telemetry_prompt_done = true;
    snap_in.show_qr = false;
    snap_in.log_lines = 25;
    snap_in.show_fps = false;
    snap_in.show_sysinfo = true;
    snap_in.quick_menu_enabled = false;

    const std::string snap = longan::telemetry_settings_snapshot(snap_in);
    CHECK(!snap.empty() && snap.size() <= longan::k_telemetry_max_settings_bytes &&
              snap.find("default_input=pad2kbm;") == 0 &&
              snap.find(";mouse_speed=75;") != std::string::npos &&
              snap.find(";pad_vibration=0;") != std::string::npos &&
              snap.find(";win11_personality=1;") != std::string::npos &&
              snap.find(";fsb_decode=1;") != std::string::npos &&
              snap.find(";mods_enabled=0;") != std::string::npos &&
              snap.find(";resolution_scale=125;") != std::string::npos &&
              snap.find(";memory_budget_mb=5120;") != std::string::npos &&
              snap.find(";vsync=0;") != std::string::npos &&
              snap.find(";texture_quality=3") != std::string::npos,
          "settings snapshot serializes compact key=value;... within 512 chars");
    CHECK(snap.find("network_games_root") == std::string::npos &&
              snap.find("SecretHost") == std::string::npos &&
              snap.find("mod_path") == std::string::npos &&
              snap.find("mod_profile") == std::string::npos &&
              snap.find("Alice") == std::string::npos &&
              snap.find("launch_args") == std::string::npos &&
              snap.find("required_services") == std::string::npos &&
              snap.find("custom_priv_svc") == std::string::npos &&
              snap.find("crash_report") == std::string::npos &&
              snap.find("telemetry_prompt_done") == std::string::npos &&
              snap.find("show_qr") == std::string::npos &&
              snap.find("log_lines") == std::string::npos &&
              snap.find("show_fps") == std::string::npos &&
              snap.find("show_sysinfo") == std::string::npos &&
              snap.find("quick_menu_enabled") == std::string::npos,
          "settings snapshot excludes paths, names, user-identifying strings, and UI/meta fields");

    snap_in.default_input = "C:\\Users\\Bob";
    const std::string sanitized_input_snap = longan::telemetry_settings_snapshot(snap_in);
    CHECK(sanitized_input_snap.find("Bob") == std::string::npos &&
              sanitized_input_snap.find("default_input=unknown;") == 0,
          "non-enum default_input sanitized to unknown");

    // 512-char cap enforced when recording oversized settings string
    longan::telemetry_begin_session("SettingsCapGame", "capset.exe");
    longan::telemetry_launch_input cap_li;
    cap_li.phase = longan::launch_phase::native_entry;
    cap_li.outcome = longan::launch_outcome::guest_exit;
    cap_li.code = 0;
    for (int i = 0; i < 40; ++i) {
      if (!cap_li.settings.empty()) cap_li.settings.push_back(';');
      cap_li.settings += "setting_key_" + std::to_string(i) + "=" + std::to_string(i * 10);
    }
    CHECK(longan::telemetry_record_launch(local_state, true, cap_li),
          "launch record with oversized settings queued");
    const auto cap_files = longan::telemetry_queue_files(local_state);
    const std::string cap_json = cap_files.empty() ? std::string() : slurp(cap_files.back());
    const std::string recorded_settings = extract_json_string_field(cap_json, "settings");
    CHECK(!recorded_settings.empty() &&
              recorded_settings.size() <= longan::k_telemetry_max_settings_bytes &&
              recorded_settings.back() != ';' &&
              recorded_settings.find("setting_key_0=0") == 0,
          "recorded settings field clamped cleanly to <= 512 chars");
    longan::telemetry_purge_queue(local_state);

    longan::settings_load(local_state);
    const auto def = longan::settings_get_global();
    CHECK(!def.crash_report && !def.telemetry_prompt_done,
          "crash_report and telemetry_prompt_done default to false");

    auto updated = def;
    updated.telemetry_prompt_done = true;
    updated.crash_report = true;
    CHECK(longan::settings_store(updated, local_state), "settings_store saves prompt+opt-in");
    longan::settings_load(local_state);
    const auto reloaded = longan::settings_get_global();
    CHECK(reloaded.telemetry_prompt_done && reloaded.crash_report,
          "settings_load restores telemetry_prompt_done and crash_report");

    const std::string djson = longan::dashboard_settings_json(reloaded);
    CHECK(djson.find("\"crash_report\":true") != std::string::npos,
          "dashboard_settings_json exports crash_report");
    auto toggled = reloaded;
    CHECK(longan::apply_dashboard_settings("{\"crash_report\":false}", toggled) &&
              !toggled.crash_report,
          "apply_dashboard_settings updates crash_report");
  }

  system((std::string("rm -rf ") + root_tmpl).c_str());
  printf("%s: %d checks, %d failed\n",
         g_failures ? "RESULT: FAIL" : "RESULT: ALL PASS", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
