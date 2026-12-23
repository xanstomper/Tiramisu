// tiramisu/tests/test_honest_surfaces.cpp
// R5/R6/R11 honest surfaces (Wine coverage matrix 2026-12-22):
// DirectShow, DirectMusic, sensapi, rasapi32, httpapi, websocket.
//
// The contract under test is failure honesty, not functionality: every
// create/graph/music/server entry point resolves and then fails with
// its documented code and a nulled out-pointer, so a title takes its
// no-DirectShow / no-DirectMusic fallback instead of the synthesizer's
// fake success. The exceptions must stay real: sensapi's probe answer
// is consistent with its flags (never constant-online), the error-text
// formatters format, and RAS enumeration is truthful-empty.
//
// Also pinned: CoCreateInstance for the named CLSIDs returns
// REGDB_E_CLASSNOTREG, the preflight names DirectShow/DirectMusic in
// its notes without blocking the launch, and the impl classifier
// reads NAMED_SILENT everywhere except the real probe/formatters.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_ole.h"
#include "../src/trt/engine_synthesizer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>

extern "C" {
int trt_bridge_register_honest_surfaces(void);
int trt_bridge_register_ole(void);
}

namespace {

int g_pass = 0;
int g_fail = 0;

#define CHECK(cond, what)                        \
  do {                                           \
    if (cond) {                                  \
      ++g_pass;                                  \
      printf("  PASS %s\n", what);               \
    } else {                                     \
      ++g_fail;                                  \
      printf("  FAIL %s\n", what);               \
    }                                            \
  } while (0)

void* resolve(const char* mod, const char* sym) {
  return trt_resolve_module(nullptr, mod, sym, 0);
}

constexpr i32 k_e_notimpl = static_cast<i32>(0x80004001u);
constexpr i32 k_class_e_classnotavailable = static_cast<i32>(0x80040111u);
constexpr i32 k_regdb_e_classnotreg = static_cast<i32>(0x80040154u);

// CLSID_FilterGraph {E436EBB3-524F-11CE-9F53-0020AF0BA770}, memory order.
const u8 k_clsid_filter_graph[16] = {0xB3, 0xEB, 0x36, 0xE4, 0x4F, 0x52,
                                     0xCE, 0x11, 0x9F, 0x53, 0x00, 0x20,
                                     0xAF, 0x0B, 0xA7, 0x70};
// CLSID_DirectMusicPerformance {D2AC2881-B39B-11D1-8704-00600893B1BD}.
const u8 k_clsid_dm_performance[16] = {0x81, 0x28, 0xAC, 0xD2, 0x9B, 0xB3,
                                       0xD1, 0x11, 0x87, 0x04, 0x00, 0x60,
                                       0x08, 0x93, 0xB1, 0xBD};
// IID_IUnknown {00000000-0000-0000-C000-000000000046}.
const u8 k_iid_unknown[16] = {0, 0, 0, 0, 0, 0, 0, 0,
                              0xC0, 0, 0, 0, 0, 0, 0, 0x46};

using hr0_fn = i32(TRT_GUEST_ABI*)();
using hr3_fn = i32(TRT_GUEST_ABI*)(const void*, const void*, void**);
using err_fn = u32(TRT_GUEST_ABI*)();

bool notes_name(const trt_preflight_report& rep, const char* needle) {
  for (const std::string& note : rep.notes)
    if (note.find(needle) != std::string::npos) return true;
  return false;
}

}  // namespace

int main() {
  trt_bridge_register_ole();
  trt_bridge_register_honest_surfaces();

  // --- registration: every module resolves its headline export ---
  CHECK(resolve("quartz.dll", "DllGetClassObject") != nullptr,
        "quartz resolves DllGetClassObject");
  CHECK(resolve("devenum.dll", "DllGetClassObject") != nullptr,
        "devenum resolves DllGetClassObject");
  CHECK(resolve("qcap.dll", "DllCanUnloadNow") != nullptr,
        "qcap resolves DllCanUnloadNow");
  CHECK(resolve("qedit.dll", "DllCanUnloadNow") != nullptr,
        "qedit resolves DllCanUnloadNow");
  CHECK(resolve("amstream.dll", "DllCanUnloadNow") != nullptr,
        "amstream resolves DllCanUnloadNow");
  CHECK(resolve("msdmo.dll", "DMOEnum") != nullptr,
        "msdmo resolves DMOEnum");
  CHECK(trt_module_route("strmiids.dll") == TRT_ROUTE_BUILTIN,
        "strmiids is a registered BUILTIN data module");
  CHECK(resolve("dmusic.dll", "DirectMusicCreate") != nullptr,
        "dmusic resolves DirectMusicCreate");
  CHECK(resolve("dmime.dll", "DllGetClassObject") != nullptr,
        "dmime resolves DllGetClassObject");
  CHECK(resolve("dmband.dll", "DllGetClassObject") != nullptr,
        "dmband resolves DllGetClassObject");
  CHECK(resolve("dmloader.dll", "DllGetClassObject") != nullptr,
        "dmloader resolves DllGetClassObject");
  CHECK(resolve("dmstyle.dll", "DllGetClassObject") != nullptr,
        "dmstyle resolves DllGetClassObject");
  CHECK(resolve("dmscript.dll", "DllGetClassObject") != nullptr,
        "dmscript resolves DllGetClassObject");
  CHECK(resolve("dmsynth.dll", "DllGetClassObject") != nullptr,
        "dmsynth resolves DllGetClassObject");
  CHECK(resolve("dmusic32.dll", "DllGetClassObject") != nullptr,
        "dmusic32 resolves DllGetClassObject");
  CHECK(resolve("sensapi.dll", "IsNetworkAlive") != nullptr,
        "sensapi resolves IsNetworkAlive");
  CHECK(resolve("rasapi32.dll", "RasDialW") != nullptr,
        "rasapi32 resolves RasDialW");
  CHECK(resolve("httpapi.dll", "HttpInitialize") != nullptr,
        "httpapi resolves HttpInitialize");
  CHECK(resolve("websocket.dll", "WebSocketCreateClientHandle") != nullptr,
        "websocket resolves WebSocketCreateClientHandle");

  // --- DirectShow/DirectMusic COM server honesty ---
  auto dshow_gco = (hr3_fn)resolve("quartz.dll", "DllGetClassObject");
  void* out = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1234));
  CHECK(dshow_gco && dshow_gco(k_clsid_filter_graph, k_iid_unknown, &out) ==
                         k_class_e_classnotavailable &&
            out == nullptr,
        "quartz DllGetClassObject -> CLASS_E_CLASSNOTAVAILABLE, out nulled");
  auto dm_gco = (hr3_fn)resolve("dmloader.dll", "DllGetClassObject");
  out = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1234));
  CHECK(dm_gco && dm_gco(k_clsid_dm_performance, k_iid_unknown, &out) ==
                      k_class_e_classnotavailable &&
            out == nullptr,
        "dmloader DllGetClassObject -> CLASS_E_CLASSNOTAVAILABLE, out nulled");
  auto can_unload = (hr0_fn)resolve("quartz.dll", "DllCanUnloadNow");
  CHECK(can_unload && can_unload() == 1,
        "DllCanUnloadNow -> S_FALSE (builtin never unloads)");
  auto reg_server = (hr0_fn)resolve("dmusic.dll", "DllRegisterServer");
  CHECK(reg_server && reg_server() == k_e_notimpl,
        "DllRegisterServer -> E_NOTIMPL (nothing registered)");

  // CoCreateInstance for the named CLSIDs fails honestly, out nulled.
  out = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1234));
  CHECK(ole_CoCreateInstance(k_clsid_filter_graph, nullptr, 1, k_iid_unknown,
                             &out) == k_regdb_e_classnotreg &&
            out == nullptr,
        "CoCreateInstance(CLSID_FilterGraph) -> REGDB_E_CLASSNOTREG");
  out = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1234));
  CHECK(ole_CoCreateInstance(k_clsid_dm_performance, nullptr, 1,
                             k_iid_unknown, &out) == k_regdb_e_classnotreg &&
            out == nullptr,
        "CoCreateInstance(CLSID_DirectMusicPerformance) -> "
        "REGDB_E_CLASSNOTREG");
  // CoGetClassObject must not hand out a factory for them either: the
  // factory it returns (personality is registered) must fail creation
  // with the same code. Slot 3 is IClassFactory::CreateInstance.
  void* factory = nullptr;
  const i32 gco_hr = ole_CoGetClassObject(k_clsid_filter_graph, 1, nullptr,
                                          k_iid_unknown, &factory);
  bool factory_fails = false;
  if (gco_hr == 0 && factory) {
    using create_fn = i32(TRT_GUEST_ABI*)(void*, void*, const void*, void**);
    using release_fn = u32(TRT_GUEST_ABI*)(void*);
    const void** vtbl = *reinterpret_cast<const void***>(factory);
    void* created = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1234));
    factory_fails =
        ((create_fn)vtbl[3])(factory, nullptr, k_iid_unknown, &created) ==
            k_regdb_e_classnotreg &&
        created == nullptr;
    ((release_fn)vtbl[2])(factory);
  }
  CHECK(factory_fails,
        "IClassFactory for CLSID_FilterGraph fails creation honestly");

  // DirectMusicCreate: same failure, out nulled.
  using dmc_fn = i32(TRT_GUEST_ABI*)(const void*, void**, void*);
  auto dmc = (dmc_fn)resolve("dmusic.dll", "DirectMusicCreate");
  out = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1234));
  CHECK(dmc && dmc(nullptr, &out, nullptr) == k_regdb_e_classnotreg &&
            out == nullptr,
        "DirectMusicCreate -> REGDB_E_CLASSNOTREG, out nulled");

  // DMO surface.
  using dmo_enum_fn = i32(TRT_GUEST_ABI*)(const void*, u32, u32, const void*,
                                          u32, const void*, void**);
  auto dmo_enum = (dmo_enum_fn)resolve("msdmo.dll", "DMOEnum");
  out = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1234));
  CHECK(dmo_enum &&
            dmo_enum(nullptr, 0, 0, nullptr, 0, nullptr, &out) ==
                k_e_notimpl &&
            out == nullptr,
        "DMOEnum -> E_NOTIMPL, out nulled");

  // AMGetErrorText really formats.
  using am_text_fn = u32(TRT_GUEST_ABI*)(i32, char*, u32);
  auto am_text = (am_text_fn)resolve("quartz.dll", "AMGetErrorTextA");
  char text[128] = {};
  const u32 text_len =
      am_text ? am_text(k_regdb_e_classnotreg, text, sizeof(text)) : 0;
  CHECK(text_len > 0 && text_len == strlen(text) &&
            strstr(text, "80040154") != nullptr,
        "AMGetErrorTextA formats the HRESULT");

  // --- sensapi: real probe, consistent flags, never constant-online ---
  using alive_fn = int(TRT_GUEST_ABI*)(u32*);
  auto alive = (alive_fn)resolve("sensapi.dll", "IsNetworkAlive");
  u32 flags = 0xdeadbeef;
  const int alive_ret = alive ? alive(&flags) : -1;
  CHECK(alive && ((alive_ret == 1 && flags == 0x1u) ||
                  (alive_ret == 0 && flags == 0)),
        "IsNetworkAlive answer matches its flags (live probe)");
  CHECK(alive && alive(nullptr) == 0,
        "IsNetworkAlive(NULL) -> FALSE");
  using reachable_fn = int(TRT_GUEST_ABI*)(const char*, void*);
  auto reachable =
      (reachable_fn)resolve("sensapi.dll", "IsDestinationReachableA");
  u32 qoc[4] = {sizeof(qoc), 0xdeadbeef, 7, 7};
  CHECK(reachable && reachable("", qoc) == 0,
        "IsDestinationReachableA(\"\") -> FALSE");
  CHECK(reachable && reachable(nullptr, qoc) == 0,
        "IsDestinationReachableA(NULL) -> FALSE");

  // --- rasapi32: truthful-empty enum, named dial failure ---
  using ras_enum_fn = u32(TRT_GUEST_ABI*)(void*, u32*, u32*);
  auto ras_enum = (ras_enum_fn)resolve("rasapi32.dll", "RasEnumConnectionsW");
  u32 cb = 4096, count = 99;
  CHECK(ras_enum && ras_enum(nullptr, &cb, &count) == 0 && count == 0 &&
            cb == 0,
        "RasEnumConnectionsW -> success, zero connections");
  using ras_dial_fn = u32(TRT_GUEST_ABI*)(const void*, const u16*, void*, u32,
                                          void*, void**);
  auto ras_dial = (ras_dial_fn)resolve("rasapi32.dll", "RasDialW");
  out = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1234));
  CHECK(ras_dial &&
            ras_dial(nullptr, nullptr, nullptr, 0, nullptr, &out) == 50 &&
            out == nullptr,
        "RasDialW -> ERROR_NOT_SUPPORTED, connection nulled");
  using ras_hangup_fn = u32(TRT_GUEST_ABI*)(void*);
  auto ras_hangup = (ras_hangup_fn)resolve("rasapi32.dll", "RasHangUpW");
  CHECK(ras_hangup && ras_hangup(nullptr) == 6,
        "RasHangUpW -> ERROR_INVALID_HANDLE");
  using ras_text_fn = u32(TRT_GUEST_ABI*)(u32, char*, u32);
  auto ras_text = (ras_text_fn)resolve("rasapi32.dll", "RasGetErrorStringA");
  char ras_buf[128] = {};
  CHECK(ras_text && ras_text(50, ras_buf, sizeof(ras_buf)) == 0 &&
            strstr(ras_buf, "50") != nullptr,
        "RasGetErrorStringA formats the code");
  char tiny[4] = {};
  CHECK(ras_text && ras_text(50, tiny, sizeof(tiny)) == 603,
        "RasGetErrorStringA tiny buffer -> ERROR_BUFFER_TOO_SMALL");

  // --- httpapi: no fake server ---
  using http_init_fn = u32(TRT_GUEST_ABI*)(u32, u32, void*);
  auto http_init = (http_init_fn)resolve("httpapi.dll", "HttpInitialize");
  CHECK(http_init && http_init(0x00020000, 1, nullptr) == 50,
        "HttpInitialize -> ERROR_NOT_SUPPORTED");
  using http_queue_fn = u32(TRT_GUEST_ABI*)(u32, const u16*, void*, u32,
                                            void**);
  auto http_queue =
      (http_queue_fn)resolve("httpapi.dll", "HttpCreateRequestQueue");
  out = nullptr;
  CHECK(http_queue &&
            http_queue(0x00020000, nullptr, nullptr, 0, &out) == 50 &&
            out == reinterpret_cast<void*>(static_cast<uintptr_t>(~0ull)),
        "HttpCreateRequestQueue -> ERROR_NOT_SUPPORTED, INVALID_HANDLE_VALUE");
  using http_close_session_fn = u32(TRT_GUEST_ABI*)(u64);
  auto http_close_session = (http_close_session_fn)resolve(
      "httpapi.dll", "HttpCloseServerSession");
  CHECK(http_close_session && http_close_session(1) == 87,
        "HttpCloseServerSession -> ERROR_INVALID_PARAMETER");

  // --- websocket: no fake handshake ---
  using ws_create_fn = i32(TRT_GUEST_ABI*)(void*, u32, void**);
  auto ws_create =
      (ws_create_fn)resolve("websocket.dll", "WebSocketCreateClientHandle");
  out = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1234));
  CHECK(ws_create && ws_create(nullptr, 0, &out) == k_e_notimpl &&
            out == nullptr,
        "WebSocketCreateClientHandle -> E_NOTIMPL, handle nulled");

  // --- x86 arity answers exist for the whole surface (conformance) ---
  CHECK(trt_abi_arg_count("quartz", "DllGetClassObject") == 3,
        "arity quartz!DllGetClassObject == 3");
  CHECK(trt_abi_arg_count("dmusic", "DirectMusicCreate") == 3,
        "arity dmusic!DirectMusicCreate == 3");
  CHECK(trt_abi_arg_count("sensapi", "IsNetworkAlive") == 1,
        "arity sensapi!IsNetworkAlive == 1");
  CHECK(trt_abi_arg_count("rasapi32", "RasDialW") == 6,
        "arity rasapi32!RasDialW == 6");
  CHECK(trt_abi_arg_count("httpapi", "HttpSendHttpResponse") == 10,
        "arity httpapi!HttpSendHttpResponse == 10");
  CHECK(trt_abi_arg_count("websocket", "WebSocketGetAction") == 7,
        "arity websocket!WebSocketGetAction == 7");

  // --- impl classifier honesty ---
  int cls = -1;
  CHECK(trt_symbol_class("quartz.dll", "DllGetClassObject", &cls) == 1 &&
            cls == TRT_IMPL_NAMED_SILENT,
        "classifier: quartz DllGetClassObject is named-silent");
  cls = -1;
  CHECK(trt_symbol_class("quartz.dll", "AMGetErrorTextA", &cls) == 1 &&
            cls == TRT_IMPL_REAL,
        "classifier: AMGetErrorTextA is real");
  cls = -1;
  CHECK(trt_symbol_class("sensapi.dll", "IsNetworkAlive", &cls) == 1 &&
            cls == TRT_IMPL_REAL,
        "classifier: IsNetworkAlive is real (live probe)");
  cls = -1;
  CHECK(trt_symbol_class("rasapi32.dll", "RasDialW", &cls) == 1 &&
            cls == TRT_IMPL_NAMED_SILENT,
        "classifier: RasDialW is named-silent");
  cls = -1;
  CHECK(trt_symbol_class("httpapi.dll", "HttpInitialize", &cls) == 1 &&
            cls == TRT_IMPL_NAMED_SILENT,
        "classifier: HttpInitialize is named-silent");
  cls = -1;
  CHECK(trt_symbol_class("websocket.dll", "WebSocketSend", &cls) == 1 &&
            cls == TRT_IMPL_NAMED_SILENT,
        "classifier: WebSocketSend is named-silent");

  // --- module-name classifiers + preflight naming ---
  CHECK(trt_directshow_module_name("quartz.dll") &&
            trt_directshow_module_name("DEVENUM.DLL") &&
            trt_directshow_module_name("msdmo.dll") &&
            !trt_directshow_module_name("dmusic.dll") &&
            !trt_directshow_module_name(nullptr),
        "DirectShow module classifier");
  CHECK(trt_directmusic_module_name("dmusic.dll") &&
            trt_directmusic_module_name("DMLOADER.DLL") &&
            trt_directmusic_module_name("dmsynth.dll") &&
            !trt_directmusic_module_name("quartz.dll") &&
            !trt_directmusic_module_name(nullptr),
        "DirectMusic module classifier");

  setenv("TRT_SYNTH_DRY_RUN", "1", 1);
  trt_engine_profile prof;
  prof.game_name = "Honest Surfaces Fixture";
  prof.main_exe_rel = "game.exe";
  prof.is_pe64 = true;
  prof.pe_scanned = true;
  prof.payload_complete = true;
  prof.imported_modules = {"d3d11.dll", "quartz.dll", "dmusic.dll"};
  trt_host_caps full{};
  full.d3d11_device = 1;
  full.d3d12_device = 1;
  full.mono_host = 1;
  full.compositor = 1;
  full.audio_device = 1;
  full.opengl_renderer = 1;
  trt_preflight_report rep;
  const int nblock = trt_engine_launch_preflight(&prof, &full, &rep);
  CHECK(nblock == 0 && rep.runnable,
        "preflight: DirectShow/DirectMusic imports do not block launch");
  CHECK(notes_name(rep, "DirectShow"),
        "preflight notes name DirectShow cutscenes unsupported");
  CHECK(notes_name(rep, "DirectMusic"),
        "preflight notes name DirectMusic score unsupported (silent)");

  printf("%s: %d passed, %d failed\n", g_fail ? "FAIL" : "PASS", g_pass,
         g_fail);
  return g_fail ? 1 : 0;
}
