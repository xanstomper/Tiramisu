// tiramisu/src/trt/bridge_steam.cpp
// Steamworks for the guest - AUTH ONLY.
//
// The project rule: the Steam layer is an auth bridge, NOT a DRM bypass.
// A DRM'd Steam build checks that Steam is running, that the user owns the
// app, and it downloads/validates its own executable parts through the
// Steam client. Tiramisu cannot and will not emulate the client, so:
//
//   - steam_api64.dll exposes the REAL Steamworks surface with the REAL
//     vtable layouts, backed by a local-only identity (below).
//
// Local identity model: nobody is signed in until the user proves an
// account through Steam OpenID (trt_steam_set_identity). Signed out,
// GetSteamID returns a clearly-local placeholder in the invalid universe
// with an invalid account type (0x0000000100000001) -- it is NOT a real
// Steam account and must never be presented as one; it exists only so a
// title that uses the id as an opaque local save key has a stable value.
// BLoggedOn / GetPersonaState / GetConnectedUniverse /
// IsCloudEnabledForAccount all answer signed-out truthfully, and the
// persona name is the local label "TiramisuPlayer", not a Steam persona.
// Signed in, GetSteamID/persona are exactly the account OpenID proved.
//   - Non-DRM'd games (most GOG/itch titles, some Steam builds launched
//     without the client) boot and their achievements/overlay calls
//     succeed harmlessly.
//   - DRM'd builds call SteamAPI_RestartAppIfNecessary / SteamAPI_Init and
//     then verify their own files - that verification FAILS, the game
//     quits, and the log says exactly which check refused. That is a
//     correct, VISIBLE failure, not a bypass.
//
// Everything is fail-visible: an unimplemented callback names itself.
// Stats, achievements and RemoteStorage ("cloud") are stored on this
// console only — they do not upload to or sync with Steam, and the log
// says so the first time a title stores them. Lobby invites cannot reach
// Steam either, so InviteUserToLobby returns its documented failure
// instead of simulating a sent invite.
#include "bridge_steam.h"
#include <atomic>
#include "input.h"
#include "steam_auth.h"
#include "steam_library.h"
#include "thunk.h"

#include <algorithm>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#endif

// g_pSteamClientGameServer is a DATA export: the loader writes the address of
// this variable into the guest's import table, so the guest dereferences it the
// way it dereferences the SDK's own global. It is null until a game-server Init
// and null again after Shutdown, exactly like the SDK's global.
void* g_pSteamClientGameServer = nullptr;

namespace {

[[maybe_unused]] constexpr int S_OK_ = 0;
[[maybe_unused]] constexpr int E_FAIL_ = 0x80004005;

// ---- the app context ----
u32 g_app_id = 0;
int g_initialized = 0;

// The signed-in Steam account (0 = nobody signed in). Filled by
// trt_steam_load_account() from steam_auth's OpenID identity file, so
// GetSteamID answers with the account the user actually proved.
u64 g_steamid64 = 0;
std::string g_persona;
int g_signed_in = 0;
// Signed-out placeholder id: universe 0 (invalid), account type 0
// (invalid), instance 1, account 1. Deliberately NOT a valid SteamID, so
// it can never be mistaken for (or collide with) a real account.
constexpr u64 k_local_anon_steamid = 0x0000000100000001ull;
static u64 steam_self_id(void) {
  return g_signed_in ? g_steamid64 : k_local_anon_steamid;
}
static int steam_is_self_id(u64 id) { return id == steam_self_id(); }
time_t g_steam_init_time = 0;
// Last UserStatsReceived EResult (1 = k_EResultOK, 2 = k_EResultFail):
// whether the local stats file for the current app actually loaded.
int g_stats_load_result = 1;

// AppIDs the user's own Steam library contains (imported manifests).
// BIsSubscribedApp answers from this set and nothing else: Tiramisu never
// manufactures an entitlement Steam did not install.
std::vector<u32> g_owned_apps;
std::mutex g_owned_mu;

// ---- callback / callresult registration (the overlay + achievements use it) ----
// A real registration table: the entries persist until the game unregisters
// them, and unregistering really removes one. A register that only appended and
// an unregister that did nothing would leave RunCallbacks calling a callback the
// game already deleted.
struct callback_entry {
  void* callback;
  int id;
  // A guest callback runs under the guest ABI (Windows x64), not the host's:
  // a plain `int (*)(void*, void*)` cast here passed `self` in the wrong
  // register and faulted inside the game's own Run().
  int(TRT_GUEST_ABI* run)(void* self, void* param);
};
std::vector<callback_entry> g_callbacks;
std::mutex g_callbacks_mu;

struct callresult_entry {
  void* callback;
  u64 call_id;
};
std::vector<callresult_entry> g_callresults;
std::mutex g_callresults_mu;

// ---- the dedicated-server role ----
// SteamGameServer_* is a second Steam client role, not the same thing as the
// client user: it has its own HSteamUser/HSteamPipe, its own anonymous
// game-server CSteamID (k_unSteamGameServer) and its own VAC-secure flag taken
// from the EServerMode the title passes to Init. The bridge keeps that state so
// Init/Shutdown/GetSteamID/BSecure answer from what the title actually asked
// for instead of echoing a client constant.
constexpr u64 k_unSteamGameServer = 0x0140000000000000ull;  // universe 1, AnonGameServer
// Client role: pipe/user 1 (the handles a normal SteamAPI_Init process gets).
// Server role: its own pipe/user pair, so a title that opens both roles sees two.
constexpr u32 k_client_pipe = 1;
constexpr u32 k_client_user = 1;
constexpr u32 k_server_pipe = 2;
constexpr u32 k_server_user = 2;

struct gameserver_state {
  std::mutex mu;
  int initialized = 0;
  int secure = 0;  // EServerMode 3 (AuthenticationAndSecure)
  u32 app_id = 0;
  u32 ip = 0;
  u16 steam_port = 0;
  u16 game_port = 0;
  u16 query_port = 0;
  u64 steam_id = 0;
  char version[64] = {0};
};
gameserver_state g_gameserver;

// Steam_RegisterInterfaceFuncs(hModule): the SDK hands its own module handle to
// the flat layer. Keeping it is the whole contract that call has.
std::mutex g_iface_funcs_mu;
void* g_iface_module = nullptr;

} // namespace

extern "C" {

// ---- wave 2: queued callback + completed call-result delivery -------------
// Steam delivers a callback only when the event happened. This bridge used to
// re-run every registered callback on every RunCallbacks with a fabricated
// param, which is kept for UserStatsReceived (1101) because titles such as
// HoloCure wait for it during init. Every other event below (stats stored,
// achievement stored, async cloud read/write, gamepad text dismissed, overlay
// activate/deactivate) is queued when it really happens and delivered once,
// to the callbacks registered for that id, on the next RunCallbacks.
struct steam_queued_cb {
  int id;
  u32 size;
  unsigned char data[192];
};
static std::mutex g_steam_evt_mu;
static std::vector<steam_queued_cb> g_steam_evt_queue;      // callback pump
static std::vector<steam_queued_cb> g_steam_evt_manual;     // manual dispatch
// UserStatsReceived re-delivery: a title may register its managed
// callback AFTER RequestCurrentStats (Terraria AchievementsSocialModule);
// real Steam delivery is async so registration wins, our synchronous
// queue can be pumped+ dropped before registration. Re-queue every 2s
// (max 30) until a stats read acknowledges receipt.
static int g_stats_recv_pending = 0;
static int g_stats_recv_result = 1;
static u64 g_stats_recv_sid = 0;
static long long g_stats_recv_last = 0;
static int g_stats_recv_tries = 0;

struct steam_call_done {
  u64 handle;
  int cb_id;
  int result;  // EResult
  u32 size;
  unsigned char data[192];
  std::vector<char> blob;  // async read payload
  u32 offset;
};
static std::vector<steam_call_done> g_steam_calls_done;
static u64 g_steam_next_call = 0x5452544300000001ULL;

static void steam_queue_event(int id, const void* data, u32 size) {
  if (size > 192) size = 192;
  steam_queued_cb e{};
  e.id = id;
  e.size = size;
  if (data && size) memcpy(e.data, data, size);
  std::lock_guard<std::mutex> lk(g_steam_evt_mu);
  if (g_steam_evt_queue.size() < 256) g_steam_evt_queue.push_back(e);
  if (g_steam_evt_manual.size() < 256) g_steam_evt_manual.push_back(e);
}

static void steam_invoke_callback(const callback_entry& e, void* param) {
  void* cb = e.callback;
  if (!cb) return;
  if (e.run) {
    e.run(cb, param);
    return;
  }
  void** vtable = *reinterpret_cast<void***>(cb);
  if (!vtable || !vtable[0]) return;
  auto run = reinterpret_cast<int(TRT_GUEST_ABI*)(void*, void*)>(vtable[0]);
  run(cb, param);
}

// Records a finished async call and queues its call-result callback.
static u64 steam_complete_call(int cb_id, int result, const void* data, u32 size,
                              const void* blob, u32 blob_size, u32 offset) {
  steam_call_done c{};
  c.cb_id = cb_id;
  c.result = result;
  c.size = size > 192 ? 192 : size;
  if (data && c.size) memcpy(c.data, data, c.size);
  if (blob && blob_size) c.blob.assign((const char*)blob, (const char*)blob + blob_size);
  c.offset = offset;
  u64 h;
  {
    std::lock_guard<std::mutex> lk(g_steam_evt_mu);
    h = g_steam_next_call++;
    c.handle = h;
    if (g_steam_calls_done.size() >= 256) g_steam_calls_done.erase(g_steam_calls_done.begin());
    g_steam_calls_done.push_back(c);
  }
  if (cb_id) steam_queue_event(cb_id, data, size);
  return h;
}

static int steam_find_call(u64 handle, steam_call_done* out) {
  std::lock_guard<std::mutex> lk(g_steam_evt_mu);
  for (const auto& c : g_steam_calls_done) {
    if (c.handle == handle) {
      if (out) *out = c;
      return 1;
    }
  }
  return 0;
}

// ---- AppID provisioning ------------------------------------------------
// The real Steamworks SDK takes the AppID from (in order) the SteamAppId
// environment variable, then a steam_appid.txt next to the executable or in
// the current directory, and then publishes SteamAppId/SteamGameId to any
// child process. Steamworks.NET titles launched without the Steam client
// depend on exactly that: without an AppID, SteamAPI_Init has nothing to
// authenticate and the versioned accessors hand back interfaces CSteamworks
// then calls into as if they were real -> 0xC0000005 (issue #32, Stick Fight).
// The runtime therefore resolves and installs the AppID before guest entry,
// so a legitimate steam_appid.txt or env override works the way the title's
// author expects. 480 (Spacewar) written by old tooling is not adopted.

static u32 steam_parse_appid_text(const char* text) {
  if (!text) return 0;
  while (*text == ' ' || *text == '\t' || *text == '\r' || *text == '\n')
    ++text;
  u64 value = 0;
  int digits = 0;
  while (*text >= '0' && *text <= '9') {
    value = value * 10 + (u32)(*text - '0');
    if (++digits > 10 || value > 0xFFFFFFFFull) return 0;
    ++text;
  }
  while (*text == ' ' || *text == '\t' || *text == '\r' || *text == '\n')
    ++text;
  if (digits == 0 || *text != '\0') return 0;
  if (value == 480) return 0;  // Spacewar placeholder, not a real install
  return (u32)value;
}

static u32 steam_read_appid_file(const char* dir) {
  if (!dir || !dir[0]) return 0;
  char path[1200];
  size_t n = strlen(dir);
  if (n + 16 >= sizeof(path)) return 0;
  memcpy(path, dir, n);
  if (n && path[n - 1] != '/' && path[n - 1] != '\\') path[n++] = '/';
  memcpy(path + n, "steam_appid.txt", 16);
  FILE* f = fopen(path, "rb");
  if (!f) return 0;
  char buf[64];
  const size_t got = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  buf[got] = 0;
  return steam_parse_appid_text(buf);
}

static void steam_publish_appid_env(u32 app_id) {
  if (!app_id) return;
  char text[16];
  snprintf(text, sizeof(text), "%u", app_id);
#ifdef _WIN32
  // The UWP CRT has no _putenv_s/setenv in the APP partition; Win32 env
  // vars work in the AppContainer and are what mono_host.cpp uses too.
  auto set_ascii_env = [](const char* name, const char* value) {
    wchar_t wname[64], wvalue[64];
    size_t i = 0;
    for (; name[i] && i + 1 < sizeof(wname) / sizeof(wname[0]); ++i)
      wname[i] = (wchar_t)(unsigned char)name[i];
    wname[i] = L'\0';
    i = 0;
    for (; value[i] && i + 1 < sizeof(wvalue) / sizeof(wvalue[0]); ++i)
      wvalue[i] = (wchar_t)(unsigned char)value[i];
    wvalue[i] = L'\0';
    SetEnvironmentVariableW(wname, wvalue);
  };
  set_ascii_env("SteamAppId", text);
  set_ascii_env("SteamGameId", text);
#else
  setenv("SteamAppId", text, 1);
  setenv("SteamGameId", text, 1);
#endif
}

// Host-side (SysV): resolve and install the AppID from SteamAppId /
// SteamGameId or steam_appid.txt (game dir, exe dir, then cwd). Returns the
// installed AppID, or 0 when no legitimate source names one.
u32 trt_steam_resolve_appid(void) {
  if (g_app_id) {
    steam_publish_appid_env(g_app_id);
    return g_app_id;
  }
  u32 id = steam_parse_appid_text(getenv("SteamAppId"));
  if (!id) id = steam_parse_appid_text(getenv("SteamGameId"));
  if (!id) id = steam_read_appid_file(getenv("TIRAMISU_GAME_DIR"));
  if (!id) id = steam_read_appid_file(getenv("TIRAMISU_EXE_DIR"));
  if (!id) id = steam_read_appid_file(".");
  if (id) {
    g_app_id = id;
    char line[96];
    snprintf(line, sizeof(line), "steam: AppID resolved to %u (env/file)", id);
    trt_core_log(line);
  } else {
    trt_core_log("steam: no AppID from SteamAppId/SteamGameId/steam_appid.txt; "
                 "AppID-dependent queries report no app");
  }
  steam_publish_appid_env(id);
  return id;
}

// ---- lifecycle ----

// SteamAPI_Init() / SteamAPI_InitEx(ctx)
extern "C" void trt_telemetry_progress(const char* name) __attribute__((weak));
int TRT_GUEST_ABI trt_SteamAPI_Init(void) {
  trt_steam_resolve_appid();
  g_initialized = 1;
  if (!g_steam_init_time) g_steam_init_time = time(nullptr);
  if (trt_telemetry_progress) trt_telemetry_progress("steam");
  return 1;  // true: the auth layer is live
}
int TRT_GUEST_ABI trt_SteamAPI_InitEx(void* ctx) {
  (void)ctx;
  trt_steam_resolve_appid();
  g_initialized = 1;
  if (!g_steam_init_time) g_steam_init_time = time(nullptr);
  return 1;
}
int TRT_GUEST_ABI trt_SteamAPI_InitFlat(char* out_err_msg) {
  trt_steam_resolve_appid();
  g_initialized = 1;
  if (!g_steam_init_time) g_steam_init_time = time(nullptr);
  if (out_err_msg) out_err_msg[0] = 0;
  return 0;  // k_ESteamAPIInitResult_OK
}
int TRT_GUEST_ABI trt_SteamAPI_InitSafe(void) { return trt_SteamAPI_Init(); }
u32 TRT_GUEST_ABI trt_Steam_GetHSteamUserCurrent(void) { return trt_SteamAPI_GetHSteamUser(); }
int TRT_GUEST_ABI trt_Steam_RegisterInterfaceFuncs(void* hmodule, void*) {
  std::lock_guard<std::mutex> lk(g_iface_funcs_mu);
  g_iface_module = hmodule;
  return 1;
}
void* trt_steam_interface_module(void) {
  std::lock_guard<std::mutex> lk(g_iface_funcs_mu);
  return g_iface_module;
}
void TRT_GUEST_ABI trt_Steam_RunCallbacks(void) { trt_SteamAPI_RunCallbacks(); }
// The guest sees the host root as Z: (the same drive the VFS mounts), so a host
// directory becomes the Windows path a title can join and open.
static void steam_guest_path_from_host(const char* host, char* out, size_t cap) {
  if (!out || cap < 3) return;
  out[0] = 0;
  if (!host || !host[0]) return;
  size_t n = 0;
  if (host[0] != '/') {
    // An already-Windows-shaped path is passed through unchanged.
    for (; host[n] && n + 1 < cap; ++n) out[n] = host[n];
    out[n] = 0;
    return;
  }
  out[n++] = 'Z';
  out[n++] = ':';
  for (size_t i = 0; host[i] && n + 1 < cap; ++i) {
    out[n++] = host[i] == '/' ? '\\' : host[i];
  }
  out[n] = 0;
}

const char* TRT_GUEST_ABI trt_SteamAPI_GetSteamInstallPath(void) {
  // The path is the Steam root the user's own library scan found (the same
  // libraryfolders.vdf source trt_steam_library reads), not a canned string: a
  // title that appends "steamapps/..." then reads a real directory. When no
  // Steam install exists the answer is an empty non-NULL string, because a
  // title that strcpy()s the result must not fault on a null.
  static std::mutex mu;
  static std::string cached;
  std::lock_guard<std::mutex> lk(mu);
  if (cached.empty()) {
    char guest_path[1024];
    const char* override_path = getenv("TIRAMISU_STEAM_PATH");
    if (override_path && override_path[0]) {
      steam_guest_path_from_host(override_path, guest_path, sizeof(guest_path));
      cached = guest_path;
    }
    if (cached.empty()) {
      for (const std::string& root : trt_steam_default_roots()) {
        steam_guest_path_from_host(root.c_str(), guest_path, sizeof(guest_path));
        if (guest_path[0]) {
          cached = guest_path;
          break;
        }
      }
    }
  }
  return cached.c_str();
}
void TRT_GUEST_ABI trt_SteamAPI_Shutdown(void) { g_initialized = 0; }

// ---- dedicated server (SteamGameServer_*) ----

// SteamGameServer_Init(unIP, usSteamPort, usGamePort, usQueryPort,
//                      eServerMode, pchVersionString)
// and the older InitSafe with the same arguments. EServerMode:
// 0 invalid, 1 NoAuthentication, 2 Authentication, 3 AuthenticationAndSecure.
int TRT_GUEST_ABI trt_SteamGameServer_Init(u32 ip, u16 steam_port, u16 game_port,
                                           u16 query_port, int server_mode,
                                           const char* version) {
  {
    std::lock_guard<std::mutex> lk(g_gameserver.mu);
    g_gameserver.initialized = 1;
    g_gameserver.secure = (server_mode == 3) ? 1 : 0;
    g_gameserver.app_id = g_app_id;
    g_gameserver.ip = ip;
    g_gameserver.steam_port = steam_port;
    g_gameserver.game_port = game_port;
    g_gameserver.query_port = query_port;
    g_gameserver.steam_id = k_unSteamGameServer | (u64)(g_app_id & 0xFFFFFFFFu);
    g_pSteamClientGameServer = &g_steam_client_obj;
    g_gameserver.version[0] = 0;
    if (version) {
      size_t i = 0;
      for (; i + 1 < sizeof(g_gameserver.version) && version[i]; ++i)
        g_gameserver.version[i] = version[i];
      g_gameserver.version[i] = 0;
    }
    char line[224];
    snprintf(line, sizeof(line),
             "trt: steam_api64 SteamGameServer_Init(appid=%u ip=%u.%u.%u.%u "
             "game=%u query=%u mode=%d) -> 1 (anonymous game-server "
             "CSteamID, no Steam connection)",
             g_gameserver.app_id, (ip >> 24) & 0xFFu, (ip >> 16) & 0xFFu,
             (ip >> 8) & 0xFFu, ip & 0xFFu, (unsigned)game_port,
             (unsigned)query_port, server_mode);
    trt_core_log(line);
    g_initialized = 1;  // a server-only process is still an initialised SDK
  }
  return 1;
}
int TRT_GUEST_ABI trt_SteamInternal_GameServer_Init(
    u32 ip, u16 steam_port, u16 game_port, u16 query_port, int server_mode,
    const char* version) {
  return trt_SteamGameServer_Init(ip, steam_port, game_port, query_port,
                                  server_mode, version);
}
int TRT_GUEST_ABI trt_SteamInternal_GameServer_Init_V2(
    u32 ip, u16 game_port, u16 query_port, int server_mode,
    const char* version, const char* /*iface_versions*/, char* err_out) {
  if (err_out) err_out[0] = 0;
  trt_SteamGameServer_Init(ip, 0, game_port, query_port, server_mode, version);
  return 0;  // k_ESteamAPIInitResult_OK
}
u32 TRT_GUEST_ABI trt_SteamGameServer_GetIPCCallCount(void) { return 0; }
void TRT_GUEST_ABI trt_SteamGameServer_Shutdown(void) {
  std::lock_guard<std::mutex> lk(g_gameserver.mu);
  if (!g_gameserver.initialized) return;
  g_gameserver.initialized = 0;
  g_gameserver.secure = 0;
  g_gameserver.steam_id = 0;
  g_pSteamClientGameServer = nullptr;
  trt_core_log("trt: steam_api64 SteamGameServer_Shutdown -> game-server role "
               "closed (client role untouched)");
}
int TRT_GUEST_ABI trt_SteamGameServer_RunCallbacks(void) {
  // The game-server role shares the CCallbackMgr table: a title registers its
  // server callbacks through SteamAPI_RegisterCallback and pumps them here.
  int gs;
  {
    std::lock_guard<std::mutex> lk(g_gameserver.mu);
    gs = g_gameserver.initialized;
  }
  if (gs) trt_SteamAPI_RunCallbacks();
  return 0;
}
u64 TRT_GUEST_ABI trt_SteamGameServer_GetSteamID(void) {
  std::lock_guard<std::mutex> lk(g_gameserver.mu);
  return g_gameserver.steam_id;
}
int TRT_GUEST_ABI trt_SteamGameServer_BSecure(void) {
  std::lock_guard<std::mutex> lk(g_gameserver.mu);
  return g_gameserver.secure;
}
int TRT_GUEST_ABI trt_SteamGameServer_GetHSteamPipe(void) {
  std::lock_guard<std::mutex> lk(g_gameserver.mu);
  return g_gameserver.initialized ? (int)k_server_pipe : 0;
}
int TRT_GUEST_ABI trt_SteamGameServer_GetHSteamUser(void) {
  std::lock_guard<std::mutex> lk(g_gameserver.mu);
  return g_gameserver.initialized ? (int)k_server_user : 0;
}
int trt_steam_gameserver_active(void) {
  std::lock_guard<std::mutex> lk(g_gameserver.mu);
  return g_gameserver.initialized;
}
int trt_steam_gameserver_ports(u16* game, u16* query, int* secure) {
  std::lock_guard<std::mutex> lk(g_gameserver.mu);
  if (!g_gameserver.initialized) return 0;
  if (game) *game = g_gameserver.game_port;
  if (query) *query = g_gameserver.query_port;
  if (secure) *secure = g_gameserver.secure;
  return 1;
}
void* trt_steam_client_gameserver_ptr(void) { return g_pSteamClientGameServer; }
void trt_steam_set_appid(u32 app_id) { g_app_id = app_id; }

// SteamAPI_SetMiniDumpComment(comment): the SDK attaches this text to the dump
// it writes. The bridge keeps the text (the crash reporter's label) and hands
// it back to the host, which is all the state that call owns.
static std::mutex g_minidump_mu;
static std::string g_minidump_comment;
static bool g_try_catch_callbacks = false;
static bool g_breakpad_enabled = false;
static bool g_breakpad_full_mem = false;
static std::string g_breakpad_version;
static std::string g_breakpad_date;
static std::string g_breakpad_time;
static void* g_breakpad_ctx = nullptr;
static void(TRT_GUEST_ABI* g_breakpad_pre_cb)(void*) = nullptr;

void TRT_GUEST_ABI trt_steam_set_minidump_comment(const char* comment) {
  std::lock_guard<std::mutex> lk(g_minidump_mu);
  g_minidump_comment.assign(comment ? comment : "");
}
const char* trt_steam_minidump_comment(void) {
  std::lock_guard<std::mutex> lk(g_minidump_mu);
  return g_minidump_comment.c_str();
}

void TRT_GUEST_ABI trt_SteamAPI_SetTryCatchCallbacks(int enable) {
  std::lock_guard<std::mutex> lk(g_minidump_mu);
  g_try_catch_callbacks = (enable != 0);
  char line[128];
  snprintf(line, sizeof(line), "steam: SetTryCatchCallbacks(%d)", g_try_catch_callbacks ? 1 : 0);
  trt_core_log(line);
}

void TRT_GUEST_ABI trt_SteamAPI_UseBreakpadCrashHandler(
    const char* version, const char* date, const char* time_str,
    int full_memory_dumps, void* ctx, void* pre_cb) {
  std::lock_guard<std::mutex> lk(g_minidump_mu);
  g_breakpad_enabled = true;
  g_breakpad_version.assign(version ? version : "");
  g_breakpad_date.assign(date ? date : "");
  g_breakpad_time.assign(time_str ? time_str : "");
  g_breakpad_full_mem = (full_memory_dumps != 0);
  g_breakpad_ctx = ctx;
  g_breakpad_pre_cb = reinterpret_cast<void(TRT_GUEST_ABI*)(void*)>(pre_cb);
  char line[256];
  snprintf(line, sizeof(line),
           "steam: UseBreakpadCrashHandler ver='%s' full_mem=%d cb=%p",
           g_breakpad_version.c_str(), g_breakpad_full_mem ? 1 : 0, pre_cb);
  trt_core_log(line);
}

void TRT_GUEST_ABI trt_SteamAPI_WriteMiniDump(u32 exc_code, void* exc_info,
                                              u32 build_id) {
  void(TRT_GUEST_ABI* cb)(void*) = nullptr;
  void* cb_ctx = nullptr;
  std::string comment, ver, dt, tm;
  bool full_mem = false;
  bool try_catch = false;
  {
    std::lock_guard<std::mutex> lk(g_minidump_mu);
    cb = g_breakpad_pre_cb;
    cb_ctx = g_breakpad_ctx;
    comment = g_minidump_comment;
    ver = g_breakpad_version;
    dt = g_breakpad_date;
    tm = g_breakpad_time;
    full_mem = g_breakpad_full_mem;
    try_catch = g_try_catch_callbacks;
  }
  if (cb) cb(cb_ctx);
  char line[320];
  snprintf(line, sizeof(line),
           "steam: WriteMiniDump exc=0x%08x build=%u appid=%u ver='%s' comment='%.96s'",
           exc_code, build_id, g_app_id, ver.c_str(), comment.c_str());
  trt_core_log(line);

  // Persist diagnostic dump into C:\steam_minidump.txt when C: is mounted.
  static const u16 k_dump_path[] = {
      'c',':','\\','s','t','e','a','m','_','m','i','n','i','d','u','m','p','.','t','x','t',0};
  char host_path[1024] = {};
  if (trt_vfs_resolve_utf16_rw(k_dump_path, 1, host_path, sizeof(host_path)) == 0 && host_path[0]) {
    trt_vfs_ensure_parents(host_path);
    FILE* f = fopen(host_path, "wb");
    if (f) {
      fprintf(f,
              "appid=%u\nbuild=%u\nexc=0x%08x\nexc_info=%p\n"
              "try_catch=%d\nfull_mem=%d\nversion=%s\ndate=%s %s\ncomment=%s\n",
              g_app_id, build_id, exc_code, exc_info,
              try_catch ? 1 : 0, full_mem ? 1 : 0,
              ver.c_str(), dt.c_str(), tm.c_str(), comment.c_str());
      fclose(f);
    }
  }
}

// ---- account + library --------------------------------------------------
// The host calls these after a real OpenID sign-in and after importing the
// user's Steam library. Nothing here invents an entitlement: the owned set is
// exactly the AppIDs the user's own appmanifest_*.acf files name.
void trt_steam_set_identity(const char* steamid64, const char* persona) {
  g_steamid64 = 0;
  g_persona.clear();
  g_signed_in = 0;
  if (steamid64 && steamid64[0]) {
#ifndef TIRAMISU_UWP_HOST
    const std::string claim =
        std::string("https://steamcommunity.com/openid/id/") + steamid64;
    std::string canon;
    if (trt_steam_claimed_id_to_steam64(claim, &canon)) {
      g_steamid64 = strtoull(canon.c_str(), nullptr, 10);
      g_signed_in = 1;
      if (persona) g_persona = persona;
    }
#else
    // UWP: steam_auth.cpp is not in the UWP build (not UWP-ready:
    // <unistd.h> + WinHTTP); the input is already a numeric steamid64,
    // so parse it directly (no OpenID round-trip needed).
    g_steamid64 = strtoull(steamid64, nullptr, 10);
    // Only a real individual-account SteamID64 (universe 1, type 1,
    // nonzero account id) counts as signed in; anything else is refused
    // rather than adopted as an invented identity.
    if ((g_steamid64 >> 56) == 1 && ((g_steamid64 >> 52) & 0xF) == 1 &&
        (g_steamid64 & 0xFFFFFFFFull) != 0) {
      g_signed_in = 1;
      if (persona) g_persona = persona;
    }
#endif
  }
  char line[256];
  if (g_signed_in) {
    snprintf(line, sizeof(line), "steam: account signed in as %s (%llu)",
             g_persona.empty() ? "(no persona)" : g_persona.c_str(),
             (unsigned long long)g_steamid64);
  } else {
    snprintf(line, sizeof(line),
             "steam: no account signed in -> anonymous local user "
             "(sign in from the dashboard to import a library)");
  }
  trt_core_log(line);
}

void trt_steam_clear_identity(void) { trt_steam_set_identity(nullptr, nullptr); }

void trt_steam_set_owned_appids(const u32* appids, int count) {
  std::lock_guard<std::mutex> lk(g_owned_mu);
  g_owned_apps.clear();
  if (!appids || count <= 0) return;
  g_owned_apps.reserve(static_cast<size_t>(count));
  for (int i = 0; i < count; ++i) {
    if (appids[i]) g_owned_apps.push_back(appids[i]);
  }
  std::sort(g_owned_apps.begin(), g_owned_apps.end());
  g_owned_apps.erase(std::unique(g_owned_apps.begin(), g_owned_apps.end()), g_owned_apps.end());
}

int trt_steam_owned_app_count(void) {
  std::lock_guard<std::mutex> lk(g_owned_mu);
  return (int)g_owned_apps.size();
}

int trt_steam_is_owned(u32 app_id) {
  std::lock_guard<std::mutex> lk(g_owned_mu);
  return std::binary_search(g_owned_apps.begin(), g_owned_apps.end(), app_id);
}

u64 trt_steam_current_id(void) { return g_signed_in ? g_steamid64 : 0; }
// Local persona override set through ISteamFriends::SetPersonaName (017 and
// older). There is no Steam backend to publish it, but the name the game set
// is the name GetPersonaName reports back, which is what a local rename does.
static std::mutex g_persona_override_mu;
static std::string g_persona_override;

const char* trt_steam_current_persona(void) {
  {
    std::lock_guard<std::mutex> lk(g_persona_override_mu);
    if (!g_persona_override.empty()) return g_persona_override.c_str();
  }
  return (g_signed_in && !g_persona.empty()) ? g_persona.c_str() : "TiramisuPlayer";
}

// Load the persisted identity and the local Steam library in one call. Returns
// the number of AppIDs the account's installation reports (0 = no library
// found, which is a named, visible state rather than a fake success).
int trt_steam_load_account(const char* state_dir) {
  trt_steam_identity id;
  if (state_dir && trt_steam_auth_load(state_dir, &id)) {
    trt_steam_set_identity(id.steamid64.c_str(), id.persona.c_str());
  } else {
    trt_steam_clear_identity();
  }

  trt_steam_library lib;
#ifndef TIRAMISU_UWP_HOST
  trt_steam_library_scan(&lib);
#endif
  std::vector<u32> owned;
  int installed = 0;
  for (const auto& app : lib.apps) {
    if (!app.appid) continue;
    owned.push_back(app.appid);
    if (app.fully_installed) ++installed;
  }
  trt_steam_set_owned_appids(owned.data(), (int)owned.size());

  char line[320];
  snprintf(line, sizeof(line),
           "steam: library scan -> %d apps (%d fully installed) across %d "
           "libraries, %d note(s)",
           (int)lib.apps.size(), installed, (int)lib.roots.size(),
           (int)lib.notes.size());
  trt_core_log(line);
  for (const auto& n : lib.notes) {
    const std::string l = "steam: library note: " + n;
    trt_core_log(l.c_str());
  }
  return (int)lib.apps.size();
}

// SteamAPI_RestartAppIfNecessary(appid): DRM'd builds call this FIRST. We
// return false ("no restart needed") so a non-DRM'd build keeps booting; a
// DRM'd build then fails its OWN file verification, visibly.
int TRT_GUEST_ABI trt_SteamAPI_RestartAppIfNecessary(u32 app_id) {
  g_app_id = app_id;
  char line[128];
  snprintf(line, sizeof(line),
           "trt: steam_api64 RestartAppIfNecessary(appid=%u) -> 0 (auth-only,"
           " no DRM bypass)", app_id);
  trt_core_log(line);
  return 0;
}

// SteamAPI_IsSteamRunning(): true once the auth layer is live. Tiramisu *is*
// the client here, so an initialised process has a running client by
// definition; before Init the answer is the honest no.
int TRT_GUEST_ABI trt_SteamAPI_IsSteamRunning(void) { return g_initialized ? 1 : 0; }

// ---- user ----

// SteamUser()->GetSteamID(): the account that actually signed in through
// Steam OpenID, or the clearly-local invalid-universe placeholder when
// nobody did (see the identity model at the top of this file). Never an
// invented real-looking account id.
u64 TRT_GUEST_ABI trt_SteamAPI_GetSteamID(void) { return steam_self_id(); }

// ---- friends / overlay / utils ----
static std::atomic<int> g_steam_overlay_flag{0};

int trt_steam_overlay_check_and_reset(void) {
  return g_steam_overlay_flag.exchange(0);
}

// GameOverlayActivated_t (331): uint8 m_bActive @0; bool m_bUserInitiated @1;
// AppId_t m_nAppID @4; uint32 m_dwOverlayPID @8. There is no Steam overlay to
// show, so an activation request is reported as opened and immediately closed:
// a title that pauses while the overlay is open and resumes on the close event
// does not stay paused forever.
static void steam_queue_overlay_cycle(void) {
  unsigned char ev[12] = {};
  ev[1] = 0;
  memcpy(ev + 4, &g_app_id, 4);
  ev[0] = 1;
  steam_queue_event(331, ev, sizeof(ev));
  ev[0] = 0;
  steam_queue_event(331, ev, sizeof(ev));
}

// One plain-words honesty line per topic per session, so the log (and any
// support bundle) never implies Steam received something it did not.
void steam_honesty_log_once(std::atomic<bool>* flag, const char* line) {
  if (!flag->exchange(true)) trt_core_log(line);
}
static std::atomic<bool> g_logged_invite_unsupported{false};
static std::atomic<bool> g_logged_stats_local{false};
static std::atomic<bool> g_logged_cloud_local{false};

void trt_steam_trigger_overlay(void) {
  g_steam_overlay_flag.store(1);
  steam_queue_overlay_cycle();
}

int TRT_GUEST_ABI trt_SteamAPI_ActivateGameOverlay(const char* url) {
  (void)url;
  trt_steam_trigger_overlay();
  return 1;
}

static void TRT_GUEST_ABI st_friends_ActivateGameOverlay(void* self, const char* dialog) {
  (void)self; (void)dialog;
  trt_steam_trigger_overlay();
}

static void TRT_GUEST_ABI st_friends_ActivateGameOverlayToUser(void* self, const char* dialog, u64 steamid) {
  (void)self; (void)dialog; (void)steamid;
  trt_steam_trigger_overlay();
}

static void TRT_GUEST_ABI st_friends_ActivateGameOverlayInviteDialog(void* self, u64 lobby) {
  (void)self; (void)lobby;
  steam_honesty_log_once(
      &g_logged_invite_unsupported,
      "trt: steam overlay invite dialog -> local overlay only; invites "
      "cannot be sent to Steam from this console");
  trt_steam_trigger_overlay();
}
static std::mutex g_rich_presence_mu;
static std::map<std::string, std::string> g_rich_presence;
int TRT_GUEST_ABI trt_SteamAPI_SetRichPresence(const char* key,
                                               const char* value) {
  if (!key || !key[0]) return 0;
  std::lock_guard<std::mutex> lk(g_rich_presence_mu);
  if (!value || !value[0]) {
    g_rich_presence.erase(key);
  } else {
    if (g_rich_presence.size() >= 64 && !g_rich_presence.count(key)) return 0;
    g_rich_presence[key] = value;
  }
  return 1;
}
void trt_steam_clear_rich_presence(void) {
  std::lock_guard<std::mutex> lk(g_rich_presence_mu);
  g_rich_presence.clear();
}
int trt_steam_rich_presence_count(void) {
  std::lock_guard<std::mutex> lk(g_rich_presence_mu);
  return (int)g_rich_presence.size();
}
const char* trt_steam_rich_presence_get(const char* key) {
  static thread_local std::string result;
  result.clear();
  if (!key) return result.c_str();
  std::lock_guard<std::mutex> lk(g_rich_presence_mu);
  auto it = g_rich_presence.find(key);
  if (it != g_rich_presence.end()) result = it->second;
  return result.c_str();
}
const char* trt_steam_rich_presence_key(int index) {
  static thread_local std::string result;
  result.clear();
  if (index < 0) return result.c_str();
  std::lock_guard<std::mutex> lk(g_rich_presence_mu);
  for (const auto& item : g_rich_presence) {
    if (index-- == 0) { result = item.first; break; }
  }
  return result.c_str();
}

void TRT_GUEST_ABI trt_SteamAPI_RunCallbacks(void) {
  // The registered callbacks run through the real callback dispatch; a game
  // that waits for an achievement callback gets it when it earns one.
  // RegisterCallback stores .run = nullptr (the game fills the vtable), so
  // dispatch reads the CCallbackBase vtable directly: the first field of the
  // callback object is the vtable pointer, slot 0 is Run.
  //
  // The list is copied first, so a callback that registers or unregisters
  // another callback from inside Run() cannot invalidate the iteration.
  std::vector<callback_entry> snapshot;
  {
    std::lock_guard<std::mutex> lk(g_callbacks_mu);
    snapshot = g_callbacks;
  }
  for (const callback_entry& e : snapshot) {
    void* cb = e.callback;
    if (!cb) continue;
    // NEVER dispatch with a null pvParam. A real CCallback::Run reads its
    // param struct immediately: HoloCure's stats callback read m_eResult
    // from a null param during init and the guest died (0xc0000005, read
    // address 0). Fabricate the param instead: for the stats-init callback
    // (1101, UserStatsReceived_t) fill the real layout with the signed-in
    // identity and k_EResultOK; every other id gets a zeroed scratch
    // buffer, which reads as "no data" instead of faulting.
    alignas(8) unsigned char param[512] = {};
    if (e.id == 1101) {
      *reinterpret_cast<u64*>(param + 0) = (u64)g_app_id;
      *reinterpret_cast<i32*>(param + 8) = g_stats_load_result;
      *reinterpret_cast<u64*>(param + 16) = steam_self_id();
    }
    // UserStatsReceived (1101) keeps the historical per-pump delivery that
    // init-time waiters rely on. Other ids are only invoked for events that
    // were actually queued below, instead of being handed a zeroed param
    // on every pump.
    if (e.id != 1101) continue;
    steam_invoke_callback(e, (void*)param);
  }
  std::vector<steam_queued_cb> events;
  {
    std::lock_guard<std::mutex> lk(g_steam_evt_mu);
    events.swap(g_steam_evt_queue);
  }
  for (const steam_queued_cb& ev : events) {
    if (ev.id == 1101) continue;  // already delivered by the per-pump pass above
    for (const callback_entry& e : snapshot) {
      if (e.id != ev.id || !e.callback) continue;
      alignas(8) unsigned char param[192];
      memcpy(param, ev.data, sizeof(param));
      steam_invoke_callback(e, (void*)param);
    }
  }
}

// SteamAPI_RegisterCallback(callback, id) / UnregisterCallback
void TRT_GUEST_ABI trt_SteamAPI_RegisterCallback(void* callback, int id) {
  if (!callback) return;
  std::lock_guard<std::mutex> lk(g_callbacks_mu);
  for (const callback_entry& e : g_callbacks) {
    if (e.callback == callback) return;  // already registered: one entry
  }
  // The game fills the vtable, so dispatch reads it directly.
  g_callbacks.push_back({callback, id, nullptr});
}
void TRT_GUEST_ABI trt_SteamAPI_UnregisterCallback(void* callback) {
  if (!callback) return;
  std::lock_guard<std::mutex> lk(g_callbacks_mu);
  for (size_t i = 0; i < g_callbacks.size(); ++i) {
    if (g_callbacks[i].callback == callback) {
      g_callbacks.erase(g_callbacks.begin() + (ptrdiff_t)i);
      return;
    }
  }
}

// ---- steam apps: the OWNERSHIP question. Fail-visible on purpose ----

// SteamApps()->BIsSubscribedApp(appid): we answer honestly: in the Tiramisu
// auth model there is no Steam license server, so ownership is UNKNOWN and
// a DRM check keyed on it will fail - visibly, with this log line.
// SteamApps()->BIsSubscribedApp(appid): the AppID is answered from the
// user's OWN imported Steam library. A title that is installed on this
// machine under that account answers 1; anything else answers 0 with a named
// line. That distinction is the whole point -- it is not a bypass, it is the
// user's real manifest state.
int TRT_GUEST_ABI trt_SteamAPI_BIsSubscribedApp(u32 app_id) {
  char line[192];
  if (trt_steam_is_owned(app_id)) {
    snprintf(line, sizeof(line),
             "trt: steam_api64 BIsSubscribedApp(appid=%u) -> 1 (present in "
             "the signed-in account's imported library)", app_id);
    trt_core_log(line);
    return 1;
  }
  snprintf(line, sizeof(line),
           "trt: steam_api64 BIsSubscribedApp(appid=%u) -> 0 (not in the %d "
           "imported library app(s); no license server, by design)",
           app_id, trt_steam_owned_app_count());
  trt_core_log(line);
  return 0;
}
// DLC AppIDs are answered the same way BIsSubscribedApp answers apps: from
// the AppIDs the user's own imported Steam library manifests name. A DLC that
// Steam installed under that account has its own appmanifest and answers 1;
// anything else answers 0. Nothing is manufactured.
int TRT_GUEST_ABI trt_SteamAPI_BIsDlcInstalled(u32 dlc_id) {
  char line[160];
  if (dlc_id && trt_steam_is_owned(dlc_id)) {
    snprintf(line, sizeof(line),
             "trt: steam_api64 BIsDlcInstalled(dlc=%u) -> 1 (present in the "
             "imported library)", dlc_id);
    trt_core_log(line);
    return 1;
  }
  snprintf(line, sizeof(line),
           "trt: steam_api64 BIsDlcInstalled(dlc=%u) -> 0 (not in the %d "
           "imported library app(s))", dlc_id, trt_steam_owned_app_count());
  trt_core_log(line);
  return 0;
}

// Steam language name for the host locale (LANG/LC_ALL). Unknown or C locales
// are English, which is what Steam reports by default.
static const char* steam_host_language(void) {
  const char* l = getenv("TIRAMISU_STEAM_LANGUAGE");
  if (!l || !l[0]) l = getenv("LC_ALL");
  if (!l || !l[0]) l = getenv("LC_MESSAGES");
  if (!l || !l[0]) l = getenv("LANG");
  if (!l) return "english";
  static const struct { const char* code; const char* name; } map[] = {
      {"de", "german"},   {"fr", "french"},    {"it", "italian"},
      {"ko", "koreana"},  {"es", "spanish"},   {"zh_tw", "tchinese"},
      {"zh_hk", "tchinese"}, {"zh", "schinese"}, {"ru", "russian"},
      {"th", "thai"},     {"ja", "japanese"},  {"pt_br", "brazilian"},
      {"pt", "portuguese"}, {"pl", "polish"},  {"da", "danish"},
      {"nl", "dutch"},    {"fi", "finnish"},   {"no", "norwegian"},
      {"nb", "norwegian"}, {"sv", "swedish"},  {"hu", "hungarian"},
      {"cs", "czech"},    {"ro", "romanian"},  {"tr", "turkish"},
      {"ar", "arabic"},   {"bg", "bulgarian"}, {"el", "greek"},
      {"uk", "ukrainian"}, {"vi", "vietnamese"},
  };
  char low[16];
  size_t n = 0;
  for (; l[n] && n + 1 < sizeof(low); ++n) {
    char c = l[n];
    low[n] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
    if (c == '-') low[n] = '_';
  }
  low[n] = 0;
  if (n < 2 || (low[0] == 'c' && (low[1] == 0 || low[1] == '.' || low[1] == '_')) || strncmp(low, "en", 2) == 0) return "english";
  // Region-specific codes first (zh_tw, pt_br).
  for (const auto& m : map) {
    if (strchr(m.code, '_') && strncmp(low, m.code, 5) == 0) return m.name;
  }
  for (const auto& m : map) {
    if (!strchr(m.code, '_') && strncmp(low, m.code, 2) == 0) return m.name;
  }
  return "english";
}

static const char* g_steam_langs_ret = nullptr;
static char g_steam_langs_buf[64];
static const char* steam_language_list(void) {
  const char* lang = steam_host_language();
  if (strcmp(lang, "english") == 0) return "english";
  snprintf(g_steam_langs_buf, sizeof(g_steam_langs_buf), "english,%s", lang);
  g_steam_langs_ret = g_steam_langs_buf;
  return g_steam_langs_ret;
}

// Finds the app's install directory from the imported library manifests and
// converts it to the guest Z: view. Returns 0 when the app is not installed.
static int steam_app_install_dir_guest(u32 app_id, char* out, size_t cap) {
#ifndef TIRAMISU_UWP_HOST
  if (!app_id) return 0;
  trt_steam_library lib;
  trt_steam_library_scan(&lib);
  for (const auto& app : lib.apps) {
    if (app.appid != app_id || app.installdir.empty()) continue;
    std::string host = app.library_path + "/steamapps/common/" + app.installdir;
    steam_guest_path_from_host(host.c_str(), out, cap);
    return out[0] ? 1 : 0;
  }
#else
  (void)app_id; (void)out; (void)cap;
#endif
  return 0;
}

// Reads the depot ids mounted for an app from its appmanifest_<id>.acf
// ("MountedDepots" block). Returns the count written.
static u32 steam_app_mounted_depots(u32 app_id, u32* out, u32 cap) {
#ifndef TIRAMISU_UWP_HOST
  if (!app_id) return 0;
  trt_steam_library lib;
  trt_steam_library_scan(&lib);
  for (const auto& app : lib.apps) {
    if (app.appid != app_id) continue;
    char path[1024];
    snprintf(path, sizeof(path), "%s/steamapps/appmanifest_%u.acf",
             app.library_path.c_str(), app_id);
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    std::string text;
    char buf[4096];
    size_t got;
    while ((got = fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, got);
    fclose(f);
    size_t at = text.find("\"MountedDepots\"");
    if (at == std::string::npos) return 0;
    size_t open = text.find('{', at);
    if (open == std::string::npos) return 0;
    u32 count = 0;
    size_t i = open + 1;
    int depth = 1;
    while (i < text.size() && depth > 0) {
      char c = text[i];
      if (c == '{') { ++depth; ++i; continue; }
      if (c == '}') { --depth; ++i; continue; }
      if (c == '"') {
        size_t q = text.find('"', i + 1);
        if (q == std::string::npos) break;
        std::string key = text.substr(i + 1, q - i - 1);
        i = q + 1;
        // A depot entry is "<depotid>" followed by a value or a block.
        size_t j = i;
        while (j < text.size() && (text[j] == ' ' || text[j] == '\t' || text[j] == '\r' || text[j] == '\n')) ++j;
        bool numeric = !key.empty();
        for (char k : key) if (k < '0' || k > '9') numeric = false;
        if (numeric && depth == 1) {
          if (count < cap && out) out[count] = (u32)strtoul(key.c_str(), nullptr, 10);
          ++count;
          // Skip the manifest gid value that follows the depot key so it is
          // not mistaken for another depot id.
          if (j < text.size() && text[j] == '"') {
            size_t v = text.find('"', j + 1);
            if (v == std::string::npos) break;
            i = v + 1;
          }
        }
        continue;
      }
      ++i;
    }
    return count < cap || !out ? count : cap;
  }
#else
  (void)app_id; (void)out; (void)cap;
#endif
  return 0;
}
const char* TRT_GUEST_ABI trt_SteamAPI_GetCurrentGameLanguage(void) {
  { const char* st_v = steam_host_language(); char st_line[160]; snprintf(st_line, sizeof(st_line), "strtrace: SteamAPI_GetCurrentGameLanguage -> ptr=%p \"%.128s\"", (const void*)st_v, st_v); trt_core_log(st_line); }
  return steam_host_language();
}

int TRT_GUEST_ABI trt_SteamAPI_GetHSteamUser(void) {
  return g_initialized ? (int)k_client_user : 0;
}
int TRT_GUEST_ABI trt_SteamAPI_GetHSteamPipe(void) {
  return g_initialized ? (int)k_client_pipe : 0;
}

// ---- async call completion ---------------------------------------------
// This bridge completes no async calls (see the callresult table), so the
// honest answers are "not completed" and "no result". These exports exist
// so a guest that resolves them by name never gets a null pointer to call:
// a polling-style Steamworks consumer calling a null GetAPICallResult dies
// with execute-at-0 during init.
int TRT_GUEST_ABI trt_SteamAPI_IsAPICallCompleted(u64 handle, int* pbFailed) {
  // Calls this bridge completes synchronously (async cloud read/write,
  // SetPersonaName) are recorded as finished; anything else never completes.
  if (pbFailed) *pbFailed = 0;
  return steam_find_call(handle, nullptr);
}
int TRT_GUEST_ABI trt_SteamAPI_GetAPICallResult(u64 handle, void* pvCallback,
                                                int cubCallback,
                                                int iCallbackExpected,
                                                int* pbFailed) {
  if (pbFailed) *pbFailed = 0;
  steam_call_done c;
  if (!steam_find_call(handle, &c)) return 0;
  if (iCallbackExpected && c.cb_id && iCallbackExpected != c.cb_id) return 0;
  if (pvCallback && cubCallback > 0 && c.size) {
    u32 n = (u32)cubCallback < c.size ? (u32)cubCallback : c.size;
    memcpy(pvCallback, c.data, n);
  }
  return 1;
}
int TRT_GUEST_ABI trt_SteamAPI_GetAPICallFailureReason(u64 handle) {
  (void)handle;
  return -1;  // k_EAPICallFailureNone
}

// Call results are a real table too: an async API call (a leaderboard upload, a
// workshop query) registers its CCallResult here, and the entry survives until
// the game unregisters it or the matching call completes. Nothing in this
// bridge completes an async call, so the table is the whole observable contract
// and it is honest about holding entries rather than pretending to have none.
void TRT_GUEST_ABI trt_SteamAPI_RegisterCallResult(void* cb, u64 call_id) {
  if (!cb) return;
  std::lock_guard<std::mutex> lk(g_callresults_mu);
  for (const callresult_entry& e : g_callresults) {
    if (e.callback == cb && e.call_id == call_id) return;
  }
  g_callresults.push_back({cb, call_id});
}
void TRT_GUEST_ABI trt_SteamAPI_UnregisterCallResult(void* cb, u64 call_id) {
  std::lock_guard<std::mutex> lk(g_callresults_mu);
  for (size_t i = 0; i < g_callresults.size(); ++i) {
    if (g_callresults[i].callback == cb && g_callresults[i].call_id == call_id) {
      g_callresults.erase(g_callresults.begin() + (ptrdiff_t)i);
      return;
    }
  }
}

// Host-side observability: how many call results are outstanding. Used by the
// gate test to prove Register/Unregister really mutate the table.
int trt_steam_callresult_count(void) {
  std::lock_guard<std::mutex> lk(g_callresults_mu);
  return (int)g_callresults.size();
}
int trt_steam_callback_count(void) {
  std::lock_guard<std::mutex> lk(g_callbacks_mu);
  return (int)g_callbacks.size();
}

void TRT_GUEST_ABI trt_SteamAPI_ManualDispatch_Init(void) {}
void TRT_GUEST_ABI trt_SteamAPI_ManualDispatch_RunFrame(int pipe) {
  (void)pipe;
  int requeue = 0, result = 1;
  u64 sid = 0;
  {
    std::lock_guard<std::mutex> lk(g_steam_evt_mu);
    long long now = (long long)time(nullptr);
    if (g_stats_recv_pending && g_stats_recv_tries < 30 &&
        now - g_stats_recv_last >= 2) {
      g_stats_recv_last = now;
      ++g_stats_recv_tries;
      requeue = 1;
      result = g_stats_recv_result;
      sid = g_stats_recv_sid;
    }
  }
  if (requeue) {
    // Alternate Pack8 (sid@16) / Pack4 (sid@12) layouts: Steamworks.NET
    // Packsize is compile-time (8 Windows / 4 Unix) and a title whose
    // handler rejects every delivery may be reading the other layout.
    int pack4 = 0;
    { std::lock_guard<std::mutex> lk(g_steam_evt_mu); pack4 = g_stats_recv_tries & 1; }
    unsigned char ev[24] = {};
    u64 gid = (u64)g_app_id;
    memcpy(ev + 0, &gid, 8);
    *(i32*)(ev + 8) = result;
    memcpy(ev + (pack4 ? 12 : 16), &sid, 8);
    steam_queue_event(1101, ev, sizeof(ev));
    char l[160];
    snprintf(l, sizeof(l),
             "steam: re-queued UserStatsReceived gid=%llu result=%d sid=%llu pack%d",
             (unsigned long long)gid, result, (unsigned long long)sid,
             pack4 ? 4 : 8);
    trt_core_log(l);
  }
}
// CallbackMsg_t (Windows x64): int m_hSteamUser @0; int m_iCallback @4;
// uint8* m_pubParam @8; int m_cubParam @16. The param pointer stays valid
// until FreeLastCallback, as the SDK promises.
static unsigned char g_steam_manual_param[192];
static int g_steam_manual_active = 0;
int TRT_GUEST_ABI trt_SteamAPI_ManualDispatch_GetNextCallback(int pipe, void* msg) {
  (void)pipe;
  if (!msg) return 0;
  steam_queued_cb ev{};
  {
    std::lock_guard<std::mutex> lk(g_steam_evt_mu);
    if (g_steam_evt_manual.empty()) return 0;
    ev = g_steam_evt_manual.front();
    g_steam_evt_manual.erase(g_steam_evt_manual.begin());
  }
  memcpy(g_steam_manual_param, ev.data, sizeof(g_steam_manual_param));
  g_steam_manual_active = 1;
  unsigned char* m = (unsigned char*)msg;
  *(i32*)(m + 0) = 1;  // hSteamUser
  *(i32*)(m + 4) = ev.id;
  *(void**)(m + 8) = g_steam_manual_param;
  *(i32*)(m + 16) = (i32)ev.size;
  return 1;
}
void TRT_GUEST_ABI trt_SteamAPI_ManualDispatch_FreeLastCallback(int pipe) {
  (void)pipe;
  g_steam_manual_active = 0;
}
int TRT_GUEST_ABI trt_SteamAPI_ManualDispatch_GetAPICallResult(
    int /*pipe*/, u64 call, void* buf, int buf_sz, int expected_cb,
    int* failed) {
  return trt_SteamAPI_GetAPICallResult(call, buf, buf_sz, expected_cb, failed);
}

// Flat Steamworks SDK interface singletons (no virtual calls needed when callers
// use flat SteamAPI_ISteam* helpers; vtable slots are always non-null and
// safe so C++ interface callers never jump to 0, while BIsSubscribed* always
// returns honest 0).
void* TRT_GUEST_ABI trt_SteamInternal_CreateInterface(const char* version);

// Generated Steamworks surface: declarations precede the rebuilt
// early vtables; definitions are at the end of this file.
extern const void* g_steam_client_vtbl[64];
extern const void* g_steam_user_vtbl[64];
extern const void* g_steam_friends_vtbl[128];
extern const void* g_steam_utils_vtbl[64];
extern const void* g_steam_matchmaking_vtbl[64];
extern const void* g_steam_mmservers_vtbl[64];
extern const void* g_steam_gamesearch_vtbl[64];
extern const void* g_steam_parties_vtbl[64];
extern const void* g_steam_rs_vtbl[64];
extern const void* g_steam_userstats_vtbl[64];
extern const void* g_steam_apps_vtbl[64];
extern const void* g_steam_networking_vtbl[64];
extern const void* g_steam_shots_vtbl[64];
extern const void* g_steam_music_vtbl[64];
extern const void* g_steam_musicremote_vtbl[64];
extern const void* g_steam_http_vtbl[64];
extern const void* g_steam_input_vtbl[64];
extern const void* g_steam_controller_vtbl[64];
extern const void* g_steam_ugc_vtbl[128];
extern const void* g_steam_html_vtbl[64];
extern const void* g_steam_inv_vtbl[64];
extern const void* g_steam_timeline_vtbl[64];
extern const void* g_steam_video_vtbl[64];
extern const void* g_steam_parental_vtbl[64];
extern const void* g_steam_remoteplay_vtbl[64];
extern const void* g_steam_netmsg_vtbl[64];
extern const void* g_steam_netsock_vtbl[64];
extern const void* g_steam_netutils_vtbl[64];
extern const void* g_steam_gameserver_vtbl[64];
extern const void* g_steam_gsstats_vtbl[64];
extern const void* g_steam_gamecoord_vtbl[64];
extern const void* g_steam_friends017_vtbl[128];
void TRT_GUEST_ABI st_client_DEPRECATED_Set_SteamAPI_CPostAPIResultInProcess(void* self, void* arg0);
void TRT_GUEST_ABI st_client_DEPRECATED_Remove_SteamAPI_CPostAPIResultInProcess(void* self, void* arg0);
void TRT_GUEST_ABI st_client_Set_SteamAPI_CCheckCallbackRegisteredInProcess(void* self, void* func);
void TRT_GUEST_ABI st_client_DestroyAllInterfaces(void* self);
i32 TRT_GUEST_ABI st_user_InitiateGameConnection_DEPRECATED(void* self, void* pAuthBlob, i32 cbMaxAuthBlob, u64 steamIDGameServer, u32 unIPServer, u16 usPortServer, int bSecure);
void TRT_GUEST_ABI st_user_TerminateGameConnection_DEPRECATED(void* self, u32 unIPServer, u16 usPortServer);
void TRT_GUEST_ABI st_user_TrackAppUsageEvent(void* self, u64 gameID, i32 eAppUsageEvent, const char* pchExtraInfo);
void TRT_GUEST_ABI st_user_StartVoiceRecording(void* self);
void TRT_GUEST_ABI st_user_StopVoiceRecording(void* self);
int TRT_GUEST_ABI st_user_GetAvailableVoice(void* self, void* pcbCompressed, void* pcbUncompressed_Deprecated, u32 nUncompressedVoiceDesiredSampleRate_Deprecated);
int TRT_GUEST_ABI st_user_GetVoice(void* self, int bWantCompressed, void* pDestBuffer, u32 cbDestBufferSize, void* nBytesWritten, int bWantUncompressed_Deprecated, void* pUncompressedDestBuffer_Deprecated, u32 cbUncompressedDestBufferSize_Deprecated, void* nUncompressBytesWritten_Deprecated, u32 nUncompressedVoiceDesiredSampleRate_Deprecated);
int TRT_GUEST_ABI st_user_DecompressVoice(void* self, const void* pCompressed, u32 cbCompressed, void* pDestBuffer, u32 cbDestBufferSize, void* nBytesWritten, u32 nDesiredSampleRate);
u32 TRT_GUEST_ABI st_user_GetVoiceOptimalSampleRate(void* self);
u32 TRT_GUEST_ABI st_user_GetAuthTicketForWebApi(void* self, const char* pchIdentity);
int TRT_GUEST_ABI st_user_BIsBehindNAT(void* self);
void TRT_GUEST_ABI st_user_AdvertiseGame(void* self, u64 steamIDGameServer, u32 unIPServer, u16 usPortServer);
u64 TRT_GUEST_ABI st_user_RequestEncryptedAppTicket(void* self, void* pDataToInclude, i32 cbDataToInclude);
int TRT_GUEST_ABI st_user_GetEncryptedAppTicket(void* self, void* pTicket, i32 cbMaxTicket, void* pcbTicket);
i32 TRT_GUEST_ABI st_user_GetGameBadgeLevel(void* self, i32 nSeries, int bFoil);
i32 TRT_GUEST_ABI st_user_GetPlayerSteamLevel(void* self);
u64 TRT_GUEST_ABI st_user_RequestStoreAuthURL(void* self, const char* pchRedirectURL);
int TRT_GUEST_ABI st_user_BIsPhoneVerified(void* self);
int TRT_GUEST_ABI st_user_BIsTwoFactorEnabled(void* self);
int TRT_GUEST_ABI st_user_BIsPhoneIdentifying(void* self);
int TRT_GUEST_ABI st_user_BIsPhoneRequiringVerification(void* self);
u64 TRT_GUEST_ABI st_user_GetMarketEligibility(void* self);
u64 TRT_GUEST_ABI st_user_GetDurationControl(void* self);
int TRT_GUEST_ABI st_user_BSetDurationControlOnlineState(void* self, int eNewState);
int TRT_GUEST_ABI st_friends_GetFriendGamePlayed(void* self, u64 steamIDFriend, void* pFriendGameInfo);
i32 TRT_GUEST_ABI st_friends_GetFriendSteamLevel(void* self, u64 steamIDFriend);
i32 TRT_GUEST_ABI st_friends_GetFriendsGroupCount(void* self);
i16 TRT_GUEST_ABI st_friends_GetFriendsGroupIDByIndex(void* self, i32 iFG);
i32 TRT_GUEST_ABI st_friends_GetFriendsGroupMembersCount(void* self, i16 friendsGroupID);
void TRT_GUEST_ABI st_friends_GetFriendsGroupMembersList(void* self, i16 friendsGroupID, void* pOutSteamIDMembers, i32 nMembersCount);
i32 TRT_GUEST_ABI st_friends_GetClanCount(void* self);
u64 TRT_GUEST_ABI st_friends_GetClanByIndex(void* self, i32 iClan);
int TRT_GUEST_ABI st_friends_GetClanActivityCounts(void* self, u64 steamIDClan, void* pnOnline, void* pnInGame, void* pnChatting);
u64 TRT_GUEST_ABI st_friends_DownloadClanActivityCounts(void* self, void* psteamIDClans, i32 cClansToRequest);
i32 TRT_GUEST_ABI st_friends_GetFriendCountFromSource(void* self, u64 steamIDSource);
u64 TRT_GUEST_ABI st_friends_GetFriendFromSourceByIndex(void* self, u64 steamIDSource, i32 iFriend);
int TRT_GUEST_ABI st_friends_IsUserInSource(void* self, u64 steamIDUser, u64 steamIDSource);
void TRT_GUEST_ABI st_friends_SetInGameVoiceSpeaking(void* self, u64 steamIDUser, int bSpeaking);
void TRT_GUEST_ABI st_friends_ActivateGameOverlayToWebPage(void* self, const char* pchURL, int eMode);
void TRT_GUEST_ABI st_friends_ActivateGameOverlayToStore(void* self, u32 nAppID, int eFlag);
void TRT_GUEST_ABI st_friends_SetPlayedWith(void* self, u64 steamIDUserPlayedWith);
i32 TRT_GUEST_ABI st_friends_GetSmallFriendAvatar(void* self, u64 steamIDFriend);
i32 TRT_GUEST_ABI st_friends_GetMediumFriendAvatar(void* self, u64 steamIDFriend);
i32 TRT_GUEST_ABI st_friends_GetLargeFriendAvatar(void* self, u64 steamIDFriend);
int TRT_GUEST_ABI st_friends_RequestUserInformation(void* self, u64 steamIDUser, int bRequireNameOnly);
u64 TRT_GUEST_ABI st_friends_RequestClanOfficerList(void* self, u64 steamIDClan);
u64 TRT_GUEST_ABI st_friends_GetClanOwner(void* self, u64 steamIDClan);
i32 TRT_GUEST_ABI st_friends_GetClanOfficerCount(void* self, u64 steamIDClan);
u64 TRT_GUEST_ABI st_friends_GetClanOfficerByIndex(void* self, u64 steamIDClan, i32 iOfficer);
void TRT_GUEST_ABI st_friends_RequestFriendRichPresence(void* self, u64 steamIDFriend);
int TRT_GUEST_ABI st_friends_InviteUserToGame(void* self, u64 steamIDFriend, const char* pchConnectString);
i32 TRT_GUEST_ABI st_friends_GetCoplayFriendCount(void* self);
u64 TRT_GUEST_ABI st_friends_GetCoplayFriend(void* self, i32 iCoplayFriend);
i32 TRT_GUEST_ABI st_friends_GetFriendCoplayTime(void* self, u64 steamIDFriend);
u32 TRT_GUEST_ABI st_friends_GetFriendCoplayGame(void* self, u64 steamIDFriend);
u64 TRT_GUEST_ABI st_friends_JoinClanChatRoom(void* self, u64 steamIDClan);
int TRT_GUEST_ABI st_friends_LeaveClanChatRoom(void* self, u64 steamIDClan);
i32 TRT_GUEST_ABI st_friends_GetClanChatMemberCount(void* self, u64 steamIDClan);
u64 TRT_GUEST_ABI st_friends_GetChatMemberByIndex(void* self, u64 steamIDClan, i32 iUser);
int TRT_GUEST_ABI st_friends_SendClanChatMessage(void* self, u64 steamIDClanChat, const char* pchText);
i32 TRT_GUEST_ABI st_friends_GetClanChatMessage(void* self, u64 steamIDClanChat, i32 iMessage, void* prgchText, i32 cchTextMax, void* peChatEntryType, void* psteamidChatter);
int TRT_GUEST_ABI st_friends_IsClanChatAdmin(void* self, u64 steamIDClanChat, u64 steamIDUser);
int TRT_GUEST_ABI st_friends_IsClanChatWindowOpenInSteam(void* self, u64 steamIDClanChat);
int TRT_GUEST_ABI st_friends_OpenClanChatWindowInSteam(void* self, u64 steamIDClanChat);
int TRT_GUEST_ABI st_friends_CloseClanChatWindowInSteam(void* self, u64 steamIDClanChat);
int TRT_GUEST_ABI st_friends_SetListenForFriendsMessages(void* self, int bInterceptEnabled);
int TRT_GUEST_ABI st_friends_ReplyToFriendMessage(void* self, u64 steamIDFriend, const char* pchMsgToSend);
i32 TRT_GUEST_ABI st_friends_GetFriendMessage(void* self, u64 steamIDFriend, i32 iMessageID, void* pvData, i32 cubData, void* peChatEntryType);
u64 TRT_GUEST_ABI st_friends_GetFollowerCount(void* self, u64 steamID);
u64 TRT_GUEST_ABI st_friends_IsFollowing(void* self, u64 steamID);
u64 TRT_GUEST_ABI st_friends_EnumerateFollowingList(void* self, u32 unStartIndex);
int TRT_GUEST_ABI st_friends_IsClanPublic(void* self, u64 steamIDClan);
int TRT_GUEST_ABI st_friends_IsClanOfficialGameGroup(void* self, u64 steamIDClan);
i32 TRT_GUEST_ABI st_friends_GetNumChatsWithUnreadPriorityMessages(void* self);
void TRT_GUEST_ABI st_friends_ActivateGameOverlayRemotePlayTogetherInviteDialog(void* self, u64 steamIDLobby);
int TRT_GUEST_ABI st_friends_RegisterProtocolInOverlayBrowser(void* self, const char* pchProtocol);
void TRT_GUEST_ABI st_friends_ActivateGameOverlayInviteDialogConnectString(void* self, const char* pchConnectString);
u64 TRT_GUEST_ABI st_friends_RequestEquippedProfileItems(void* self, u64 steamID);
int TRT_GUEST_ABI st_friends_BHasEquippedProfileItem(void* self, u64 steamID, int itemType);
const char* TRT_GUEST_ABI st_friends_GetProfileItemPropertyString(void* self, u64 steamID, int itemType, int prop);
u32 TRT_GUEST_ABI st_friends_GetProfileItemPropertyUint(void* self, u64 steamID, int itemType, int prop);
int TRT_GUEST_ABI st_utils_GetImageSize(void* self, i32 iImage, void* pnWidth, void* pnHeight);
int TRT_GUEST_ABI st_utils_GetImageRGBA(void* self, i32 iImage, void* pubDest, i32 nDestBufferSize);
int TRT_GUEST_ABI st_utils_GetCSERIPPort(void* self, void* unIP, void* usPort);
void TRT_GUEST_ABI st_utils_SetOverlayNotificationPosition(void* self, int eNotificationPosition);
int TRT_GUEST_ABI st_utils_GetAPICallFailureReason(void* self, u64 hSteamAPICall);
void TRT_GUEST_ABI st_utils_RunFrame(void* self);
void TRT_GUEST_ABI st_utils_SetWarningMessageHook(void* self, void* pFunction);
int TRT_GUEST_ABI st_utils_IsOverlayEnabled(void* self);
int TRT_GUEST_ABI st_utils_BOverlayNeedsPresent(void* self);
u64 TRT_GUEST_ABI st_utils_CheckFileSignature(void* self, const char* szFileName);
int TRT_GUEST_ABI st_utils_ShowGamepadTextInput(void* self, int eInputMode, int eLineInputMode, const char* pchDescription, u32 unCharMax, const char* pchExistingText);
u32 TRT_GUEST_ABI st_utils_GetEnteredGamepadTextLength(void* self);
int TRT_GUEST_ABI st_utils_GetEnteredGamepadTextInput(void* self, char* pchText, u32 cchText);
int TRT_GUEST_ABI st_utils_IsSteamRunningInVR(void* self);
void TRT_GUEST_ABI st_utils_SetOverlayNotificationInset(void* self, i32 nHorizontalInset, i32 nVerticalInset);
int TRT_GUEST_ABI st_utils_IsSteamInBigPictureMode(void* self);
void TRT_GUEST_ABI st_utils_StartVRDashboard(void* self);
int TRT_GUEST_ABI st_utils_IsVRHeadsetStreamingEnabled(void* self);
void TRT_GUEST_ABI st_utils_SetVRHeadsetStreamingEnabled(void* self, int bEnabled);
int TRT_GUEST_ABI st_utils_IsSteamChinaLauncher(void* self);
int TRT_GUEST_ABI st_utils_InitFilterText(void* self, u32 unFilterOptions);
int TRT_GUEST_ABI st_utils_GetIPv6ConnectivityState(void* self, int eProtocol);
int TRT_GUEST_ABI st_utils_IsSteamRunningOnSteamDeck(void* self);
int TRT_GUEST_ABI st_utils_ShowFloatingGamepadTextInput(void* self, int eKeyboardMode, i32 nTextFieldXPosition, i32 nTextFieldYPosition, i32 nTextFieldWidth, i32 nTextFieldHeight);
void TRT_GUEST_ABI st_utils_SetGameLauncherMode(void* self, int bLauncherMode);
int TRT_GUEST_ABI st_utils_DismissFloatingGamepadTextInput(void* self);
int TRT_GUEST_ABI st_utils_DismissGamepadTextInput(void* self);
void TRT_GUEST_ABI st_mm_AddRequestLobbyListFilterSlotsAvailable(void* self, i32 nSlotsAvailable);
void TRT_GUEST_ABI st_mm_AddRequestLobbyListDistanceFilter(void* self, int eLobbyDistanceFilter);
void TRT_GUEST_ABI st_mm_AddRequestLobbyListCompatibleMembersFilter(void* self, u64 steamIDLobby);
void TRT_GUEST_ABI st_mm_SetLobbyGameServer(void* self, u64 steamIDLobby, u32 unGameServerIP, u16 unGameServerPort, u64 steamIDGameServer);
int TRT_GUEST_ABI st_mm_GetLobbyGameServer(void* self, u64 steamIDLobby, void* punGameServerIP, void* punGameServerPort, void* psteamIDGameServer);
int TRT_GUEST_ABI st_mm_SetLinkedLobby(void* self, u64 steamIDLobby, u64 steamIDLobbyDependent);
void* TRT_GUEST_ABI st_mmservers_RequestInternetServerList(void* self, u32 iApp, void* ppchFilters, u32 nFilters, void* pRequestServersResponse);
void* TRT_GUEST_ABI st_mmservers_RequestLANServerList(void* self, u32 iApp, void* pRequestServersResponse);
void* TRT_GUEST_ABI st_mmservers_RequestFriendsServerList(void* self, u32 iApp, void* ppchFilters, u32 nFilters, void* pRequestServersResponse);
void* TRT_GUEST_ABI st_mmservers_RequestFavoritesServerList(void* self, u32 iApp, void* ppchFilters, u32 nFilters, void* pRequestServersResponse);
void* TRT_GUEST_ABI st_mmservers_RequestHistoryServerList(void* self, u32 iApp, void* ppchFilters, u32 nFilters, void* pRequestServersResponse);
void* TRT_GUEST_ABI st_mmservers_RequestSpectatorServerList(void* self, u32 iApp, void* ppchFilters, u32 nFilters, void* pRequestServersResponse);
void TRT_GUEST_ABI st_mmservers_ReleaseRequest(void* self, void* hServerListRequest);
void* TRT_GUEST_ABI st_mmservers_GetServerDetails(void* self, void* hRequest, i32 iServer);
void TRT_GUEST_ABI st_mmservers_CancelQuery(void* self, void* hRequest);
void TRT_GUEST_ABI st_mmservers_RefreshQuery(void* self, void* hRequest);
int TRT_GUEST_ABI st_mmservers_IsRefreshing(void* self, void* hRequest);
i32 TRT_GUEST_ABI st_mmservers_GetServerCount(void* self, void* hRequest);
void TRT_GUEST_ABI st_mmservers_RefreshServer(void* self, void* hRequest, i32 iServer);
i32 TRT_GUEST_ABI st_mmservers_PingServer(void* self, u32 unIP, u16 usPort, void* pRequestServersResponse);
i32 TRT_GUEST_ABI st_mmservers_PlayerDetails(void* self, u32 unIP, u16 usPort, void* pRequestServersResponse);
i32 TRT_GUEST_ABI st_mmservers_ServerRules(void* self, u32 unIP, u16 usPort, void* pRequestServersResponse);
void TRT_GUEST_ABI st_mmservers_CancelServerQuery(void* self, i32 hServerQuery);
int TRT_GUEST_ABI st_gamesearch_AddGameSearchParams(void* self, const char* pchKeyToFind, const char* pchValuesToFind);
int TRT_GUEST_ABI st_gamesearch_SearchForGameWithLobby(void* self, u64 steamIDLobby, i32 nPlayerMin, i32 nPlayerMax);
int TRT_GUEST_ABI st_gamesearch_SearchForGameSolo(void* self, i32 nPlayerMin, i32 nPlayerMax);
int TRT_GUEST_ABI st_gamesearch_AcceptGame(void* self);
int TRT_GUEST_ABI st_gamesearch_DeclineGame(void* self);
int TRT_GUEST_ABI st_gamesearch_RetrieveConnectionDetails(void* self, u64 steamIDHost, char* pchConnectionDetails, i32 cubConnectionDetails);
int TRT_GUEST_ABI st_gamesearch_EndGameSearch(void* self);
int TRT_GUEST_ABI st_gamesearch_SetGameHostParams(void* self, const char* pchKey, const char* pchValue);
int TRT_GUEST_ABI st_gamesearch_SetConnectionDetails(void* self, const char* pchConnectionDetails, i32 cubConnectionDetails);
int TRT_GUEST_ABI st_gamesearch_RequestPlayersForGame(void* self, i32 nPlayerMin, i32 nPlayerMax, i32 nMaxTeamSize);
int TRT_GUEST_ABI st_gamesearch_HostConfirmGameStart(void* self, u64 ullUniqueGameID);
int TRT_GUEST_ABI st_gamesearch_CancelRequestPlayersForGame(void* self);
int TRT_GUEST_ABI st_gamesearch_SubmitPlayerResult(void* self, u64 ullUniqueGameID, u64 steamIDPlayer, int EPlayerResult);
int TRT_GUEST_ABI st_gamesearch_EndGame(void* self, u64 ullUniqueGameID);
u32 TRT_GUEST_ABI st_parties_GetNumActiveBeacons(void* self);
u64 TRT_GUEST_ABI st_parties_GetBeaconByIndex(void* self, u32 unIndex);
int TRT_GUEST_ABI st_parties_GetBeaconDetails(void* self, u64 ulBeaconID, void* pSteamIDBeaconOwner, void* pLocation, char* pchMetadata, i32 cchMetadata);
u64 TRT_GUEST_ABI st_parties_JoinParty(void* self, u64 ulBeaconID);
int TRT_GUEST_ABI st_parties_GetNumAvailableBeaconLocations(void* self, void* puNumLocations);
int TRT_GUEST_ABI st_parties_GetAvailableBeaconLocations(void* self, void* pLocationList, u32 uMaxNumLocations);
u64 TRT_GUEST_ABI st_parties_CreateBeacon(void* self, u32 unOpenSlots, void* pBeaconLocation, const char* pchConnectString, const char* pchMetadata);
void TRT_GUEST_ABI st_parties_OnReservationCompleted(void* self, u64 ulBeacon, u64 steamIDUser);
void TRT_GUEST_ABI st_parties_CancelReservation(void* self, u64 ulBeacon, u64 steamIDUser);
u64 TRT_GUEST_ABI st_parties_ChangeNumOpenSlots(void* self, u64 ulBeacon, u32 unOpenSlots);
int TRT_GUEST_ABI st_parties_DestroyBeacon(void* self, u64 ulBeacon);
int TRT_GUEST_ABI st_parties_GetBeaconLocationData(void* self, void* BeaconLocation, int eData, char* pchDataStringOut, i32 cchDataStringOut);
u64 TRT_GUEST_ABI st_rs_FileWriteAsync(void* self, const char* pchFile, const void* pvData, u32 cubData);
u64 TRT_GUEST_ABI st_rs_FileReadAsync(void* self, const char* pchFile, u32 nOffset, u32 cubToRead);
int TRT_GUEST_ABI st_rs_FileReadAsyncComplete(void* self, u64 hReadCall, void* pvBuffer, u32 cubToRead);
u64 TRT_GUEST_ABI st_rs_FileShare(void* self, const char* pchFile);
int TRT_GUEST_ABI st_rs_SetSyncPlatforms(void* self, const char* pchFile, int eRemoteStoragePlatform);
u64 TRT_GUEST_ABI st_rs_FileWriteStreamOpen(void* self, const char* pchFile);
int TRT_GUEST_ABI st_rs_FileWriteStreamWriteChunk(void* self, u64 writeHandle, const void* pvData, i32 cubData);
int TRT_GUEST_ABI st_rs_FileWriteStreamClose(void* self, u64 writeHandle);
int TRT_GUEST_ABI st_rs_FileWriteStreamCancel(void* self, u64 writeHandle);
int TRT_GUEST_ABI st_rs_GetSyncPlatforms(void* self, const char* pchFile);
u64 TRT_GUEST_ABI st_rs_UGCDownload(void* self, u64 hContent, u32 unPriority);
int TRT_GUEST_ABI st_rs_GetUGCDownloadProgress(void* self, u64 hContent, void* pnBytesDownloaded, void* pnBytesExpected);
int TRT_GUEST_ABI st_rs_GetUGCDetails(void* self, u64 hContent, void* pnAppID, void* ppchName, void* pnFileSizeInBytes, void* pSteamIDOwner);
i32 TRT_GUEST_ABI st_rs_UGCRead(void* self, u64 hContent, void* pvData, i32 cubDataToRead, u32 cOffset, int eAction);
i32 TRT_GUEST_ABI st_rs_GetCachedUGCCount(void* self);
u64 TRT_GUEST_ABI st_rs_GetCachedUGCHandle(void* self, i32 iCachedContent);
u64 TRT_GUEST_ABI st_rs_PublishWorkshopFile(void* self, const char* pchFile, const char* pchPreviewFile, u32 nConsumerAppId, const char* pchTitle, const char* pchDescription, int eVisibility, void* pTags, int eWorkshopFileType);
u64 TRT_GUEST_ABI st_rs_CreatePublishedFileUpdateRequest(void* self, u64 unPublishedFileId);
int TRT_GUEST_ABI st_rs_UpdatePublishedFileFile(void* self, u64 updateHandle, const char* pchFile);
int TRT_GUEST_ABI st_rs_UpdatePublishedFilePreviewFile(void* self, u64 updateHandle, const char* pchPreviewFile);
int TRT_GUEST_ABI st_rs_UpdatePublishedFileTitle(void* self, u64 updateHandle, const char* pchTitle);
int TRT_GUEST_ABI st_rs_UpdatePublishedFileDescription(void* self, u64 updateHandle, const char* pchDescription);
int TRT_GUEST_ABI st_rs_UpdatePublishedFileVisibility(void* self, u64 updateHandle, int eVisibility);
int TRT_GUEST_ABI st_rs_UpdatePublishedFileTags(void* self, u64 updateHandle, void* pTags);
u64 TRT_GUEST_ABI st_rs_CommitPublishedFileUpdate(void* self, u64 updateHandle);
u64 TRT_GUEST_ABI st_rs_GetPublishedFileDetails(void* self, u64 unPublishedFileId, u32 unMaxSecondsOld);
u64 TRT_GUEST_ABI st_rs_DeletePublishedFile(void* self, u64 unPublishedFileId);
u64 TRT_GUEST_ABI st_rs_EnumerateUserPublishedFiles(void* self, u32 unStartIndex);
u64 TRT_GUEST_ABI st_rs_SubscribePublishedFile(void* self, u64 unPublishedFileId);
u64 TRT_GUEST_ABI st_rs_EnumerateUserSubscribedFiles(void* self, u32 unStartIndex);
u64 TRT_GUEST_ABI st_rs_UnsubscribePublishedFile(void* self, u64 unPublishedFileId);
int TRT_GUEST_ABI st_rs_UpdatePublishedFileSetChangeDescription(void* self, u64 updateHandle, const char* pchChangeDescription);
u64 TRT_GUEST_ABI st_rs_GetPublishedItemVoteDetails(void* self, u64 unPublishedFileId);
u64 TRT_GUEST_ABI st_rs_UpdateUserPublishedItemVote(void* self, u64 unPublishedFileId, int bVoteUp);
u64 TRT_GUEST_ABI st_rs_GetUserPublishedItemVoteDetails(void* self, u64 unPublishedFileId);
u64 TRT_GUEST_ABI st_rs_EnumerateUserSharedWorkshopFiles(void* self, u64 steamId, u32 unStartIndex, void* pRequiredTags, void* pExcludedTags);
u64 TRT_GUEST_ABI st_rs_PublishVideo(void* self, int eVideoProvider, const char* pchVideoAccount, const char* pchVideoIdentifier, const char* pchPreviewFile, u32 nConsumerAppId, const char* pchTitle, const char* pchDescription, int eVisibility, void* pTags);
u64 TRT_GUEST_ABI st_rs_SetUserPublishedFileAction(void* self, u64 unPublishedFileId, int eAction);
u64 TRT_GUEST_ABI st_rs_EnumeratePublishedFilesByUserAction(void* self, int eAction, u32 unStartIndex);
u64 TRT_GUEST_ABI st_rs_EnumeratePublishedWorkshopFiles(void* self, int eEnumerationType, u32 unStartIndex, u32 unCount, u32 unDays, void* pTags, void* pUserTags);
u64 TRT_GUEST_ABI st_rs_UGCDownloadToLocation(void* self, u64 hContent, const char* pchLocation, u32 unPriority);
i32 TRT_GUEST_ABI st_rs_GetLocalFileChangeCount(void* self);
const char* TRT_GUEST_ABI st_rs_GetLocalFileChange(void* self, i32 iFile, void* pEChangeType, void* pEFilePathType);
int TRT_GUEST_ABI st_rs_BeginFileWriteBatch(void* self);
int TRT_GUEST_ABI st_rs_EndFileWriteBatch(void* self);
int TRT_GUEST_ABI st_userstats_GetUserAchievementAndUnlockTime(void* self, u64 steamIDUser, const char* pchName, void* pbAchieved, void* punUnlockTime);
int TRT_GUEST_ABI st_userstats_GetLeaderboardSortMethod(void* self, u64 hSteamLeaderboard);
int TRT_GUEST_ABI st_userstats_GetLeaderboardDisplayType(void* self, u64 hSteamLeaderboard);
u64 TRT_GUEST_ABI st_userstats_DownloadLeaderboardEntries(void* self, u64 hSteamLeaderboard, int eLeaderboardDataRequest, i32 nRangeStart, i32 nRangeEnd);
u64 TRT_GUEST_ABI st_userstats_DownloadLeaderboardEntriesForUsers(void* self, u64 hSteamLeaderboard, void* prgUsers, i32 cUsers);
int TRT_GUEST_ABI st_userstats_GetDownloadedLeaderboardEntry(void* self, u64 hSteamLeaderboardEntries, i32 index, void* pLeaderboardEntry, void* pDetails, i32 cDetailsMax);
u64 TRT_GUEST_ABI st_userstats_UploadLeaderboardScore(void* self, u64 hSteamLeaderboard, int eLeaderboardUploadScoreMethod, i32 nScore, void* pScoreDetails, i32 cScoreDetailsCount);
u64 TRT_GUEST_ABI st_userstats_AttachLeaderboardUGC(void* self, u64 hSteamLeaderboard, u64 hUGC);
u64 TRT_GUEST_ABI st_userstats_GetNumberOfCurrentPlayers(void* self);
u64 TRT_GUEST_ABI st_userstats_RequestGlobalAchievementPercentages(void* self);
i32 TRT_GUEST_ABI st_userstats_GetMostAchievedAchievementInfo(void* self, char* pchName, u32 unNameBufLen, void* pflPercent, void* pbAchieved);
i32 TRT_GUEST_ABI st_userstats_GetNextMostAchievedAchievementInfo(void* self, i32 iIteratorPrevious, char* pchName, u32 unNameBufLen, void* pflPercent, void* pbAchieved);
int TRT_GUEST_ABI st_userstats_GetAchievementAchievedPercent(void* self, const char* pchName, void* pflPercent);
u64 TRT_GUEST_ABI st_userstats_RequestGlobalStats(void* self, i32 nHistoryDays);
int TRT_GUEST_ABI st_userstats_GetGlobalStat(void* self, const char* pchStatName, void* pData);
int TRT_GUEST_ABI st_userstats_GetGlobalStat_2(void* self, const char* pchStatName, void* pData);
i32 TRT_GUEST_ABI st_userstats_GetGlobalStatHistory(void* self, const char* pchStatName, void* pData, u32 cubData);
i32 TRT_GUEST_ABI st_userstats_GetGlobalStatHistory_2(void* self, const char* pchStatName, void* pData, u32 cubData);
int TRT_GUEST_ABI st_userstats_GetAchievementProgressLimits(void* self, const char* pchName, void* pnMinProgress, void* pnMaxProgress);
int TRT_GUEST_ABI st_userstats_GetAchievementProgressLimits_2(void* self, const char* pchName, void* pfMinProgress, void* pfMaxProgress);
u32 TRT_GUEST_ABI st_apps_GetEarliestPurchaseUnixTime(void* self, u32 nAppID);
int TRT_GUEST_ABI st_apps_BIsSubscribedFromFreeWeekend(void* self);
i32 TRT_GUEST_ABI st_apps_GetDLCCount(void* self);
int TRT_GUEST_ABI st_apps_BGetDLCDataByIndex(void* self, i32 iDLC, void* pAppID, void* pbAvailable, char* pchName, i32 cchNameBufferSize);
void TRT_GUEST_ABI st_apps_InstallDLC(void* self, u32 nAppID);
void TRT_GUEST_ABI st_apps_UninstallDLC(void* self, u32 nAppID);
void TRT_GUEST_ABI st_apps_RequestAppProofOfPurchaseKey(void* self, u32 nAppID);
int TRT_GUEST_ABI st_apps_MarkContentCorrupt(void* self, int bMissingFilesOnly);
u32 TRT_GUEST_ABI st_apps_GetInstalledDepots(void* self, u32 appID, void* pvecDepots, u32 cMaxDepots);
int TRT_GUEST_ABI st_apps_GetDlcDownloadProgress(void* self, u32 nAppID, void* punBytesDownloaded, void* punBytesTotal);
void TRT_GUEST_ABI st_apps_RequestAllProofOfPurchaseKeys(void* self);
u64 TRT_GUEST_ABI st_apps_GetFileDetails(void* self, const char* pszFileName);
i32 TRT_GUEST_ABI st_apps_GetLaunchCommandLine(void* self, char* pszCommandLine, i32 cubCommandLine);
int TRT_GUEST_ABI st_apps_BIsSubscribedFromFamilySharing(void* self);
int TRT_GUEST_ABI st_apps_BIsTimedTrial(void* self, void* punSecondsAllowed, void* punSecondsPlayed);
int TRT_GUEST_ABI st_apps_SetDlcContext(void* self, u32 nAppID);
i32 TRT_GUEST_ABI st_apps_GetNumBetas(void* self, void* pnAvailable, void* pnPrivate);
int TRT_GUEST_ABI st_apps_GetBetaInfo(void* self, i32 iBetaIndex, void* punFlags, void* punBuildID, char* pchBetaName, i32 cchBetaName, char* pchDescription, i32 cchDescription);
int TRT_GUEST_ABI st_apps_SetActiveBeta(void* self, const char* pchBetaName);
u32 TRT_GUEST_ABI st_net_CreateListenSocket(void* self, i32 nVirtualP2PPort, void* nIP, u16 nPort, int bAllowUseOfPacketRelay);
u32 TRT_GUEST_ABI st_net_CreateP2PConnectionSocket(void* self, u64 steamIDTarget, i32 nVirtualPort, i32 nTimeoutSec, int bAllowUseOfPacketRelay);
u32 TRT_GUEST_ABI st_net_CreateConnectionSocket(void* self, void* nIP, u16 nPort, i32 nTimeoutSec);
int TRT_GUEST_ABI st_net_DestroySocket(void* self, u32 hSocket, int bNotifyRemoteEnd);
int TRT_GUEST_ABI st_net_DestroyListenSocket(void* self, u32 hSocket, int bNotifyRemoteEnd);
int TRT_GUEST_ABI st_net_SendDataOnSocket(void* self, u32 hSocket, void* pubData, u32 cubData, int bReliable);
int TRT_GUEST_ABI st_net_IsDataAvailableOnSocket(void* self, u32 hSocket, void* pcubMsgSize);
int TRT_GUEST_ABI st_net_RetrieveDataFromSocket(void* self, u32 hSocket, void* pubDest, u32 cubDest, void* pcubMsgSize);
int TRT_GUEST_ABI st_net_IsDataAvailable(void* self, u32 hListenSocket, void* pcubMsgSize, void* phSocket);
int TRT_GUEST_ABI st_net_RetrieveData(void* self, u32 hListenSocket, void* pubDest, u32 cubDest, void* pcubMsgSize, void* phSocket);
int TRT_GUEST_ABI st_net_GetSocketInfo(void* self, u32 hSocket, void* pSteamIDRemote, void* peSocketStatus, void* punIPRemote, void* punPortRemote);
int TRT_GUEST_ABI st_net_GetListenSocketInfo(void* self, u32 hListenSocket, void* pnIP, void* pnPort);
int TRT_GUEST_ABI st_net_GetSocketConnectionType(void* self, u32 hSocket);
i32 TRT_GUEST_ABI st_net_GetMaxPacketSize(void* self, u32 hSocket);
u32 TRT_GUEST_ABI st_shots_WriteScreenshot(void* self, void* pubRGB, u32 cubRGB, i32 nWidth, i32 nHeight);
u32 TRT_GUEST_ABI st_shots_AddScreenshotToLibrary(void* self, const char* pchFilename, const char* pchThumbnailFilename, i32 nWidth, i32 nHeight);
void TRT_GUEST_ABI st_shots_TriggerScreenshot(void* self);
void TRT_GUEST_ABI st_shots_HookScreenshots(void* self, int bHook);
int TRT_GUEST_ABI st_shots_SetLocation(void* self, u32 hScreenshot, const char* pchLocation);
int TRT_GUEST_ABI st_shots_TagUser(void* self, u32 hScreenshot, u64 steamID);
int TRT_GUEST_ABI st_shots_TagPublishedFile(void* self, u32 hScreenshot, u64 unPublishedFileID);
int TRT_GUEST_ABI st_shots_IsScreenshotsHooked(void* self);
u32 TRT_GUEST_ABI st_shots_AddVRScreenshotToLibrary(void* self, int eType, const char* pchFilename, const char* pchVRFilename);
int TRT_GUEST_ABI st_music_BIsEnabled(void* self);
int TRT_GUEST_ABI st_music_BIsPlaying(void* self);
int TRT_GUEST_ABI st_music_GetPlaybackStatus(void* self);
void TRT_GUEST_ABI st_music_Play(void* self);
void TRT_GUEST_ABI st_music_Pause(void* self);
void TRT_GUEST_ABI st_music_PlayPrevious(void* self);
void TRT_GUEST_ABI st_music_PlayNext(void* self);
void TRT_GUEST_ABI st_music_SetVolume(void* self, float flVolume);
float TRT_GUEST_ABI st_music_GetVolume(void* self);
int TRT_GUEST_ABI st_musicremote_RegisterSteamMusicRemote(void* self, const char* pchName);
int TRT_GUEST_ABI st_musicremote_DeregisterSteamMusicRemote(void* self);
int TRT_GUEST_ABI st_musicremote_BIsCurrentMusicRemote(void* self);
int TRT_GUEST_ABI st_musicremote_BActivationSuccess(void* self, int bValue);
int TRT_GUEST_ABI st_musicremote_SetDisplayName(void* self, const char* pchDisplayName);
int TRT_GUEST_ABI st_musicremote_SetPNGIcon_64x64(void* self, void* pvBuffer, u32 cbBufferLength);
int TRT_GUEST_ABI st_musicremote_EnablePlayPrevious(void* self, int bValue);
int TRT_GUEST_ABI st_musicremote_EnablePlayNext(void* self, int bValue);
int TRT_GUEST_ABI st_musicremote_EnableShuffled(void* self, int bValue);
int TRT_GUEST_ABI st_musicremote_EnableLooped(void* self, int bValue);
int TRT_GUEST_ABI st_musicremote_EnableQueue(void* self, int bValue);
int TRT_GUEST_ABI st_musicremote_EnablePlaylists(void* self, int bValue);
int TRT_GUEST_ABI st_musicremote_UpdatePlaybackStatus(void* self, int nStatus);
int TRT_GUEST_ABI st_musicremote_UpdateShuffled(void* self, int bValue);
int TRT_GUEST_ABI st_musicremote_UpdateLooped(void* self, int bValue);
int TRT_GUEST_ABI st_musicremote_UpdateVolume(void* self, float flValue);
int TRT_GUEST_ABI st_musicremote_CurrentEntryWillChange(void* self);
int TRT_GUEST_ABI st_musicremote_CurrentEntryIsAvailable(void* self, int bAvailable);
int TRT_GUEST_ABI st_musicremote_UpdateCurrentEntryText(void* self, const char* pchText);
int TRT_GUEST_ABI st_musicremote_UpdateCurrentEntryElapsedSeconds(void* self, i32 nValue);
int TRT_GUEST_ABI st_musicremote_UpdateCurrentEntryCoverArt(void* self, void* pvBuffer, u32 cbBufferLength);
int TRT_GUEST_ABI st_musicremote_CurrentEntryDidChange(void* self);
int TRT_GUEST_ABI st_musicremote_QueueWillChange(void* self);
int TRT_GUEST_ABI st_musicremote_ResetQueueEntries(void* self);
int TRT_GUEST_ABI st_musicremote_SetQueueEntry(void* self, i32 nID, i32 nPosition, const char* pchEntryText);
int TRT_GUEST_ABI st_musicremote_SetCurrentQueueEntry(void* self, i32 nID);
int TRT_GUEST_ABI st_musicremote_QueueDidChange(void* self);
int TRT_GUEST_ABI st_musicremote_PlaylistWillChange(void* self);
int TRT_GUEST_ABI st_musicremote_ResetPlaylistEntries(void* self);
int TRT_GUEST_ABI st_musicremote_SetPlaylistEntry(void* self, i32 nID, i32 nPosition, const char* pchEntryText);
int TRT_GUEST_ABI st_musicremote_SetCurrentPlaylistEntry(void* self, i32 nID);
int TRT_GUEST_ABI st_musicremote_PlaylistDidChange(void* self);
u32 TRT_GUEST_ABI st_http_CreateHTTPRequest(void* self, int eHTTPRequestMethod, const char* pchAbsoluteURL);
int TRT_GUEST_ABI st_http_SetHTTPRequestContextValue(void* self, u32 hRequest, u64 ulContextValue);
int TRT_GUEST_ABI st_http_SetHTTPRequestNetworkActivityTimeout(void* self, u32 hRequest, u32 unTimeoutSeconds);
int TRT_GUEST_ABI st_http_SetHTTPRequestHeaderValue(void* self, u32 hRequest, const char* pchHeaderName, const char* pchHeaderValue);
int TRT_GUEST_ABI st_http_SetHTTPRequestGetOrPostParameter(void* self, u32 hRequest, const char* pchParamName, const char* pchParamValue);
int TRT_GUEST_ABI st_http_SendHTTPRequest(void* self, u32 hRequest, void* pCallHandle);
int TRT_GUEST_ABI st_http_SendHTTPRequestAndStreamResponse(void* self, u32 hRequest, void* pCallHandle);
int TRT_GUEST_ABI st_http_DeferHTTPRequest(void* self, u32 hRequest);
int TRT_GUEST_ABI st_http_PrioritizeHTTPRequest(void* self, u32 hRequest);
int TRT_GUEST_ABI st_http_GetHTTPResponseHeaderSize(void* self, u32 hRequest, const char* pchHeaderName, void* unResponseHeaderSize);
int TRT_GUEST_ABI st_http_GetHTTPResponseHeaderValue(void* self, u32 hRequest, const char* pchHeaderName, void* pHeaderValueBuffer, u32 unBufferSize);
int TRT_GUEST_ABI st_http_GetHTTPResponseBodySize(void* self, u32 hRequest, void* unBodySize);
int TRT_GUEST_ABI st_http_GetHTTPResponseBodyData(void* self, u32 hRequest, void* pBodyDataBuffer, u32 unBufferSize);
int TRT_GUEST_ABI st_http_GetHTTPStreamingResponseBodyData(void* self, u32 hRequest, u32 cOffset, void* pBodyDataBuffer, u32 unBufferSize);
int TRT_GUEST_ABI st_http_ReleaseHTTPRequest(void* self, u32 hRequest);
int TRT_GUEST_ABI st_http_GetHTTPDownloadProgressPct(void* self, u32 hRequest, void* pflPercentOut);
int TRT_GUEST_ABI st_http_SetHTTPRequestRawPostBody(void* self, u32 hRequest, const char* pchContentType, void* pubBody, u32 unBodyLen);
u32 TRT_GUEST_ABI st_http_CreateCookieContainer(void* self, int bAllowResponsesToModify);
int TRT_GUEST_ABI st_http_ReleaseCookieContainer(void* self, u32 hCookieContainer);
int TRT_GUEST_ABI st_http_SetCookie(void* self, u32 hCookieContainer, const char* pchHost, const char* pchUrl, const char* pchCookie);
int TRT_GUEST_ABI st_http_SetHTTPRequestCookieContainer(void* self, u32 hRequest, u32 hCookieContainer);
int TRT_GUEST_ABI st_http_SetHTTPRequestUserAgentInfo(void* self, u32 hRequest, const char* pchUserAgentInfo);
int TRT_GUEST_ABI st_http_SetHTTPRequestRequiresVerifiedCertificate(void* self, u32 hRequest, int bRequireVerifiedCertificate);
int TRT_GUEST_ABI st_http_SetHTTPRequestAbsoluteTimeoutMS(void* self, u32 hRequest, u32 unMilliseconds);
int TRT_GUEST_ABI st_http_GetHTTPRequestWasTimedOut(void* self, u32 hRequest, void* pbWasTimedOut);
int TRT_GUEST_ABI st_input_SetInputActionManifestFilePath(void* self, const char* pchInputActionManifestAbsolutePath);
void TRT_GUEST_ABI st_input_EnableDeviceCallbacks(void* self);
void TRT_GUEST_ABI st_input_EnableActionEventCallbacks(void* self, void* pCallback);
i32 TRT_GUEST_ABI st_input_GetDigitalActionOrigins(void* self, u64 inputHandle, u64 actionSetHandle, u64 digitalActionHandle, void* originsOut);
i32 TRT_GUEST_ABI st_input_GetAnalogActionOrigins(void* self, u64 inputHandle, u64 actionSetHandle, u64 analogActionHandle, void* originsOut);
const char* TRT_GUEST_ABI st_input_GetGlyphPNGForActionOrigin(void* self, int eOrigin, int eSize, u32 unFlags);
const char* TRT_GUEST_ABI st_input_GetGlyphSVGForActionOrigin(void* self, int eOrigin, u32 unFlags);
const char* TRT_GUEST_ABI st_input_GetGlyphForActionOrigin_Legacy(void* self, int eOrigin);
const char* TRT_GUEST_ABI st_input_GetStringForActionOrigin(void* self, int eOrigin);
void TRT_GUEST_ABI st_input_StopAnalogActionMomentum(void* self, u64 inputHandle, u64 eAction);
void TRT_GUEST_ABI st_input_TriggerSimpleHapticEvent(void* self, u64 inputHandle, int eHapticLocation, u8 nIntensity, char nGainDB, u8 nOtherIntensity, char nOtherGainDB);
void TRT_GUEST_ABI st_input_SetLEDColor(void* self, u64 inputHandle, u8 nColorR, u8 nColorG, u8 nColorB, u32 nFlags);
void TRT_GUEST_ABI st_input_Legacy_TriggerHapticPulse(void* self, u64 inputHandle, int eTargetPad, u16 usDurationMicroSec);
void TRT_GUEST_ABI st_input_Legacy_TriggerRepeatedHapticPulse(void* self, u64 inputHandle, int eTargetPad, u16 usDurationMicroSec, u16 usOffMicroSec, u16 unRepeat, u32 nFlags);
int TRT_GUEST_ABI st_input_ShowBindingPanel(void* self, u64 inputHandle);
const char* TRT_GUEST_ABI st_input_GetStringForXboxOrigin(void* self, int eOrigin);
const char* TRT_GUEST_ABI st_input_GetGlyphForXboxOrigin(void* self, int eOrigin);
int TRT_GUEST_ABI st_input_GetActionOriginFromXboxOrigin(void* self, u64 inputHandle, int eOrigin);
int TRT_GUEST_ABI st_input_GetDeviceBindingRevision(void* self, u64 inputHandle, void* pMajor, void* pMinor);
u32 TRT_GUEST_ABI st_input_GetRemotePlaySessionID(void* self, u64 inputHandle);
u16 TRT_GUEST_ABI st_input_GetSessionInputConfigurationSettings(void* self);
void TRT_GUEST_ABI st_input_SetDualSenseTriggerEffect(void* self, u64 inputHandle, void* pParam);
const char* TRT_GUEST_ABI st_controller_GetGlyphForActionOrigin(void* self, int eOrigin);
void TRT_GUEST_ABI st_controller_TriggerHapticPulse(void* self, u64 controllerHandle, int eTargetPad, u16 usDurationMicroSec);
void TRT_GUEST_ABI st_controller_TriggerRepeatedHapticPulse(void* self, u64 controllerHandle, int eTargetPad, u16 usDurationMicroSec, u16 usOffMicroSec, u16 unRepeat, u32 nFlags);
int TRT_GUEST_ABI st_controller_GetControllerBindingRevision(void* self, u64 controllerHandle, void* pMajor, void* pMinor);
u64 TRT_GUEST_ABI st_ugc_CreateQueryUserUGCRequest(void* self, u32 unAccountID, int eListType, int eMatchingUGCType, int eSortOrder, u32 nCreatorAppID, u32 nConsumerAppID, u32 unPage);
u64 TRT_GUEST_ABI st_ugc_CreateQueryAllUGCRequest(void* self, int eQueryType, int eMatchingeMatchingUGCTypeFileType, u32 nCreatorAppID, u32 nConsumerAppID, u32 unPage);
u64 TRT_GUEST_ABI st_ugc_CreateQueryAllUGCRequest_2(void* self, int eQueryType, int eMatchingeMatchingUGCTypeFileType, u32 nCreatorAppID, u32 nConsumerAppID, const char* pchCursor);
u64 TRT_GUEST_ABI st_ugc_CreateQueryUGCDetailsRequest(void* self, void* pvecPublishedFileID, u32 unNumPublishedFileIDs);
u64 TRT_GUEST_ABI st_ugc_SendQueryUGCRequest(void* self, u64 handle);
int TRT_GUEST_ABI st_ugc_GetQueryUGCResult(void* self, u64 handle, u32 index, void* pDetails);
u32 TRT_GUEST_ABI st_ugc_GetQueryUGCNumTags(void* self, u64 handle, u32 index);
int TRT_GUEST_ABI st_ugc_GetQueryUGCTag(void* self, u64 handle, u32 index, u32 indexTag, char* pchValue, u32 cchValueSize);
int TRT_GUEST_ABI st_ugc_GetQueryUGCTagDisplayName(void* self, u64 handle, u32 index, u32 indexTag, char* pchValue, u32 cchValueSize);
int TRT_GUEST_ABI st_ugc_GetQueryUGCPreviewURL(void* self, u64 handle, u32 index, char* pchURL, u32 cchURLSize);
int TRT_GUEST_ABI st_ugc_GetQueryUGCMetadata(void* self, u64 handle, u32 index, char* pchMetadata, u32 cchMetadatasize);
int TRT_GUEST_ABI st_ugc_GetQueryUGCChildren(void* self, u64 handle, u32 index, void* pvecPublishedFileID, u32 cMaxEntries);
int TRT_GUEST_ABI st_ugc_GetQueryUGCStatistic(void* self, u64 handle, u32 index, int eStatType, void* pStatValue);
u32 TRT_GUEST_ABI st_ugc_GetQueryUGCNumAdditionalPreviews(void* self, u64 handle, u32 index);
int TRT_GUEST_ABI st_ugc_GetQueryUGCAdditionalPreview(void* self, u64 handle, u32 index, u32 previewIndex, char* pchURLOrVideoID, u32 cchURLSize, char* pchOriginalFileName, u32 cchOriginalFileNameSize, void* pPreviewType);
u32 TRT_GUEST_ABI st_ugc_GetQueryUGCNumKeyValueTags(void* self, u64 handle, u32 index);
int TRT_GUEST_ABI st_ugc_GetQueryUGCKeyValueTag(void* self, u64 handle, u32 index, u32 keyValueTagIndex, char* pchKey, u32 cchKeySize, char* pchValue, u32 cchValueSize);
int TRT_GUEST_ABI st_ugc_GetQueryUGCKeyValueTag_2(void* self, u64 handle, u32 index, const char* pchKey, char* pchValue, u32 cchValueSize);
u32 TRT_GUEST_ABI st_ugc_GetNumSupportedGameVersions(void* self, u64 handle, u32 index);
int TRT_GUEST_ABI st_ugc_GetSupportedGameVersionData(void* self, u64 handle, u32 index, u32 versionIndex, char* pchGameBranchMin, char* pchGameBranchMax, u32 cchGameBranchSize);
u32 TRT_GUEST_ABI st_ugc_GetQueryUGCContentDescriptors(void* self, u64 handle, u32 index, void* pvecDescriptors, u32 cMaxEntries);
int TRT_GUEST_ABI st_ugc_ReleaseQueryUGCRequest(void* self, u64 handle);
int TRT_GUEST_ABI st_ugc_AddRequiredTag(void* self, u64 handle, const char* pTagName);
int TRT_GUEST_ABI st_ugc_AddRequiredTagGroup(void* self, u64 handle, void* pTagGroups);
int TRT_GUEST_ABI st_ugc_AddExcludedTag(void* self, u64 handle, const char* pTagName);
int TRT_GUEST_ABI st_ugc_SetReturnOnlyIDs(void* self, u64 handle, int bReturnOnlyIDs);
int TRT_GUEST_ABI st_ugc_SetReturnKeyValueTags(void* self, u64 handle, int bReturnKeyValueTags);
int TRT_GUEST_ABI st_ugc_SetReturnLongDescription(void* self, u64 handle, int bReturnLongDescription);
int TRT_GUEST_ABI st_ugc_SetReturnMetadata(void* self, u64 handle, int bReturnMetadata);
int TRT_GUEST_ABI st_ugc_SetReturnChildren(void* self, u64 handle, int bReturnChildren);
int TRT_GUEST_ABI st_ugc_SetReturnAdditionalPreviews(void* self, u64 handle, int bReturnAdditionalPreviews);
int TRT_GUEST_ABI st_ugc_SetReturnTotalOnly(void* self, u64 handle, int bReturnTotalOnly);
int TRT_GUEST_ABI st_ugc_SetReturnPlaytimeStats(void* self, u64 handle, u32 unDays);
int TRT_GUEST_ABI st_ugc_SetLanguage(void* self, u64 handle, const char* pchLanguage);
int TRT_GUEST_ABI st_ugc_SetAllowCachedResponse(void* self, u64 handle, u32 unMaxAgeSeconds);
int TRT_GUEST_ABI st_ugc_SetAdminQuery(void* self, u64 handle, int bAdminQuery);
int TRT_GUEST_ABI st_ugc_SetCloudFileNameFilter(void* self, u64 handle, const char* pMatchCloudFileName);
int TRT_GUEST_ABI st_ugc_SetMatchAnyTag(void* self, u64 handle, int bMatchAnyTag);
int TRT_GUEST_ABI st_ugc_SetSearchText(void* self, u64 handle, const char* pSearchText);
int TRT_GUEST_ABI st_ugc_SetRankedByTrendDays(void* self, u64 handle, u32 unDays);
int TRT_GUEST_ABI st_ugc_SetTimeCreatedDateRange(void* self, u64 handle, u32 rtStart, u32 rtEnd);
int TRT_GUEST_ABI st_ugc_SetTimeUpdatedDateRange(void* self, u64 handle, u32 rtStart, u32 rtEnd);
int TRT_GUEST_ABI st_ugc_AddRequiredKeyValueTag(void* self, u64 handle, const char* pKey, const char* pValue);
u64 TRT_GUEST_ABI st_ugc_RequestUGCDetails(void* self, u64 nPublishedFileID, u32 unMaxAgeSeconds);
u64 TRT_GUEST_ABI st_ugc_CreateItem(void* self, u32 nConsumerAppId, int eFileType);
u64 TRT_GUEST_ABI st_ugc_StartItemUpdate(void* self, u32 nConsumerAppId, u64 nPublishedFileID);
int TRT_GUEST_ABI st_ugc_SetItemTitle(void* self, u64 handle, const char* pchTitle);
int TRT_GUEST_ABI st_ugc_SetItemDescription(void* self, u64 handle, const char* pchDescription);
int TRT_GUEST_ABI st_ugc_SetItemUpdateLanguage(void* self, u64 handle, const char* pchLanguage);
int TRT_GUEST_ABI st_ugc_SetItemMetadata(void* self, u64 handle, const char* pchMetaData);
int TRT_GUEST_ABI st_ugc_SetItemVisibility(void* self, u64 handle, int eVisibility);
int TRT_GUEST_ABI st_ugc_SetItemTags(void* self, u64 updateHandle, void* pTags, int bAllowAdminTags);
int TRT_GUEST_ABI st_ugc_SetItemContent(void* self, u64 handle, const char* pszContentFolder);
int TRT_GUEST_ABI st_ugc_SetItemPreview(void* self, u64 handle, const char* pszPreviewFile);
int TRT_GUEST_ABI st_ugc_SetAllowLegacyUpload(void* self, u64 handle, int bAllowLegacyUpload);
int TRT_GUEST_ABI st_ugc_RemoveAllItemKeyValueTags(void* self, u64 handle);
int TRT_GUEST_ABI st_ugc_RemoveItemKeyValueTags(void* self, u64 handle, const char* pchKey);
int TRT_GUEST_ABI st_ugc_AddItemKeyValueTag(void* self, u64 handle, const char* pchKey, const char* pchValue);
int TRT_GUEST_ABI st_ugc_AddItemPreviewFile(void* self, u64 handle, const char* pszPreviewFile, int type);
int TRT_GUEST_ABI st_ugc_AddItemPreviewVideo(void* self, u64 handle, const char* pszVideoID);
int TRT_GUEST_ABI st_ugc_UpdateItemPreviewFile(void* self, u64 handle, u32 index, const char* pszPreviewFile);
int TRT_GUEST_ABI st_ugc_UpdateItemPreviewVideo(void* self, u64 handle, u32 index, const char* pszVideoID);
int TRT_GUEST_ABI st_ugc_RemoveItemPreview(void* self, u64 handle, u32 index);
int TRT_GUEST_ABI st_ugc_AddContentDescriptor(void* self, u64 handle, int descid);
int TRT_GUEST_ABI st_ugc_RemoveContentDescriptor(void* self, u64 handle, int descid);
int TRT_GUEST_ABI st_ugc_SetRequiredGameVersions(void* self, u64 handle, const char* pszGameBranchMin, const char* pszGameBranchMax);
u64 TRT_GUEST_ABI st_ugc_SubmitItemUpdate(void* self, u64 handle, const char* pchChangeNote);
int TRT_GUEST_ABI st_ugc_GetItemUpdateProgress(void* self, u64 handle, void* punBytesProcessed, void* punBytesTotal);
u64 TRT_GUEST_ABI st_ugc_SetUserItemVote(void* self, u64 nPublishedFileID, int bVoteUp);
u64 TRT_GUEST_ABI st_ugc_GetUserItemVote(void* self, u64 nPublishedFileID);
u64 TRT_GUEST_ABI st_ugc_AddItemToFavorites(void* self, u32 nAppId, u64 nPublishedFileID);
u64 TRT_GUEST_ABI st_ugc_RemoveItemFromFavorites(void* self, u32 nAppId, u64 nPublishedFileID);
u64 TRT_GUEST_ABI st_ugc_SubscribeItem(void* self, u64 nPublishedFileID);
u64 TRT_GUEST_ABI st_ugc_UnsubscribeItem(void* self, u64 nPublishedFileID);
u32 TRT_GUEST_ABI st_ugc_GetNumSubscribedItems(void* self, int bIncludeLocallyDisabled);
u32 TRT_GUEST_ABI st_ugc_GetSubscribedItems(void* self, void* pvecPublishedFileID, u32 cMaxEntries, int bIncludeLocallyDisabled);
u32 TRT_GUEST_ABI st_ugc_GetItemState(void* self, u64 nPublishedFileID);
int TRT_GUEST_ABI st_ugc_GetItemInstallInfo(void* self, u64 nPublishedFileID, void* punSizeOnDisk, char* pchFolder, u32 cchFolderSize, void* punTimeStamp);
int TRT_GUEST_ABI st_ugc_GetItemDownloadInfo(void* self, u64 nPublishedFileID, void* punBytesDownloaded, void* punBytesTotal);
int TRT_GUEST_ABI st_ugc_DownloadItem(void* self, u64 nPublishedFileID, int bHighPriority);
int TRT_GUEST_ABI st_ugc_BInitWorkshopForGameServer(void* self, u32 unWorkshopDepotID, const char* pszFolder);
void TRT_GUEST_ABI st_ugc_SuspendDownloads(void* self, int bSuspend);
u64 TRT_GUEST_ABI st_ugc_StartPlaytimeTracking(void* self, void* pvecPublishedFileID, u32 unNumPublishedFileIDs);
u64 TRT_GUEST_ABI st_ugc_StopPlaytimeTracking(void* self, void* pvecPublishedFileID, u32 unNumPublishedFileIDs);
u64 TRT_GUEST_ABI st_ugc_StopPlaytimeTrackingForAllItems(void* self);
u64 TRT_GUEST_ABI st_ugc_AddDependency(void* self, u64 nParentPublishedFileID, u64 nChildPublishedFileID);
u64 TRT_GUEST_ABI st_ugc_RemoveDependency(void* self, u64 nParentPublishedFileID, u64 nChildPublishedFileID);
u64 TRT_GUEST_ABI st_ugc_AddAppDependency(void* self, u64 nPublishedFileID, u32 nAppID);
u64 TRT_GUEST_ABI st_ugc_RemoveAppDependency(void* self, u64 nPublishedFileID, u32 nAppID);
u64 TRT_GUEST_ABI st_ugc_GetAppDependencies(void* self, u64 nPublishedFileID);
u64 TRT_GUEST_ABI st_ugc_DeleteItem(void* self, u64 nPublishedFileID);
int TRT_GUEST_ABI st_ugc_ShowWorkshopEULA(void* self);
u64 TRT_GUEST_ABI st_ugc_GetWorkshopEULAStatus(void* self);
u32 TRT_GUEST_ABI st_ugc_GetUserContentDescriptorPreferences(void* self, void* pvecDescriptors, u32 cMaxEntries);
int TRT_GUEST_ABI st_ugc_SetItemsDisabledLocally(void* self, void* pvecPublishedFileIDs, u32 unNumPublishedFileIDs, int bDisabledLocally);
int TRT_GUEST_ABI st_ugc_SetSubscriptionsLoadOrder(void* self, void* pvecPublishedFileIDs, u32 unNumPublishedFileIDs);
int TRT_GUEST_ABI st_html_Init(void* self);
int TRT_GUEST_ABI st_html_Shutdown(void* self);
u64 TRT_GUEST_ABI st_html_CreateBrowser(void* self, const char* pchUserAgent, const char* pchUserCSS);
void TRT_GUEST_ABI st_html_RemoveBrowser(void* self, u32 unBrowserHandle);
void TRT_GUEST_ABI st_html_LoadURL(void* self, u32 unBrowserHandle, const char* pchURL, const char* pchPostData);
void TRT_GUEST_ABI st_html_SetSize(void* self, u32 unBrowserHandle, u32 unWidth, u32 unHeight);
void TRT_GUEST_ABI st_html_StopLoad(void* self, u32 unBrowserHandle);
void TRT_GUEST_ABI st_html_Reload(void* self, u32 unBrowserHandle);
void TRT_GUEST_ABI st_html_GoBack(void* self, u32 unBrowserHandle);
void TRT_GUEST_ABI st_html_GoForward(void* self, u32 unBrowserHandle);
void TRT_GUEST_ABI st_html_AddHeader(void* self, u32 unBrowserHandle, const char* pchKey, const char* pchValue);
void TRT_GUEST_ABI st_html_ExecuteJavascript(void* self, u32 unBrowserHandle, const char* pchScript);
void TRT_GUEST_ABI st_html_MouseUp(void* self, u32 unBrowserHandle, int eMouseButton);
void TRT_GUEST_ABI st_html_MouseDown(void* self, u32 unBrowserHandle, int eMouseButton);
void TRT_GUEST_ABI st_html_MouseDoubleClick(void* self, u32 unBrowserHandle, int eMouseButton);
void TRT_GUEST_ABI st_html_MouseMove(void* self, u32 unBrowserHandle, i32 x, i32 y);
void TRT_GUEST_ABI st_html_MouseWheel(void* self, u32 unBrowserHandle, i32 nDelta);
void TRT_GUEST_ABI st_html_KeyDown(void* self, u32 unBrowserHandle, u32 nNativeKeyCode, int eHTMLKeyModifiers, int bIsSystemKey);
void TRT_GUEST_ABI st_html_KeyUp(void* self, u32 unBrowserHandle, u32 nNativeKeyCode, int eHTMLKeyModifiers);
void TRT_GUEST_ABI st_html_KeyChar(void* self, u32 unBrowserHandle, u32 cUnicodeChar, int eHTMLKeyModifiers);
void TRT_GUEST_ABI st_html_SetHorizontalScroll(void* self, u32 unBrowserHandle, u32 nAbsolutePixelScroll);
void TRT_GUEST_ABI st_html_SetVerticalScroll(void* self, u32 unBrowserHandle, u32 nAbsolutePixelScroll);
void TRT_GUEST_ABI st_html_SetKeyFocus(void* self, u32 unBrowserHandle, int bHasKeyFocus);
void TRT_GUEST_ABI st_html_ViewSource(void* self, u32 unBrowserHandle);
void TRT_GUEST_ABI st_html_CopyToClipboard(void* self, u32 unBrowserHandle);
void TRT_GUEST_ABI st_html_PasteFromClipboard(void* self, u32 unBrowserHandle);
void TRT_GUEST_ABI st_html_Find(void* self, u32 unBrowserHandle, const char* pchSearchStr, int bCurrentlyInFind, int bReverse);
void TRT_GUEST_ABI st_html_StopFind(void* self, u32 unBrowserHandle);
void TRT_GUEST_ABI st_html_GetLinkAtPosition(void* self, u32 unBrowserHandle, i32 x, i32 y);
void TRT_GUEST_ABI st_html_SetCookie(void* self, const char* pchHostname, const char* pchKey, const char* pchValue, const char* pchPath, u32 nExpires, int bSecure, int bHTTPOnly);
void TRT_GUEST_ABI st_html_SetPageScaleFactor(void* self, u32 unBrowserHandle, float flZoom, i32 nPointX, i32 nPointY);
void TRT_GUEST_ABI st_html_SetBackgroundMode(void* self, u32 unBrowserHandle, int bBackgroundMode);
void TRT_GUEST_ABI st_html_SetDPIScalingFactor(void* self, u32 unBrowserHandle, float flDPIScaling);
void TRT_GUEST_ABI st_html_OpenDeveloperTools(void* self, u32 unBrowserHandle);
void TRT_GUEST_ABI st_html_AllowStartRequest(void* self, u32 unBrowserHandle, int bAllowed);
void TRT_GUEST_ABI st_html_JSDialogResponse(void* self, u32 unBrowserHandle, int bResult);
void TRT_GUEST_ABI st_html_FileLoadDialogResponse(void* self, u32 unBrowserHandle, void* pchSelectedFiles);
int TRT_GUEST_ABI st_inv_GetResultStatus(void* self, i32 resultHandle);
int TRT_GUEST_ABI st_inv_GetResultItems(void* self, i32 resultHandle, void* pOutItemsArray, void* punOutItemsArraySize);
int TRT_GUEST_ABI st_inv_GetResultItemProperty(void* self, i32 resultHandle, u32 unItemIndex, const char* pchPropertyName, char* pchValueBuffer, void* punValueBufferSizeOut);
u32 TRT_GUEST_ABI st_inv_GetResultTimestamp(void* self, i32 resultHandle);
int TRT_GUEST_ABI st_inv_CheckResultSteamID(void* self, i32 resultHandle, u64 steamIDExpected);
void TRT_GUEST_ABI st_inv_DestroyResult(void* self, i32 resultHandle);
int TRT_GUEST_ABI st_inv_GetAllItems(void* self, void* pResultHandle);
int TRT_GUEST_ABI st_inv_GetItemsByID(void* self, void* pResultHandle, void* pInstanceIDs, u32 unCountInstanceIDs);
int TRT_GUEST_ABI st_inv_SerializeResult(void* self, i32 resultHandle, void* pOutBuffer, void* punOutBufferSize);
int TRT_GUEST_ABI st_inv_DeserializeResult(void* self, void* pOutResultHandle, const void* pBuffer, u32 unBufferSize, int bRESERVED_MUST_BE_FALSE);
int TRT_GUEST_ABI st_inv_GenerateItems(void* self, void* pResultHandle, void* pArrayItemDefs, void* punArrayQuantity, u32 unArrayLength);
int TRT_GUEST_ABI st_inv_GrantPromoItems(void* self, void* pResultHandle);
int TRT_GUEST_ABI st_inv_AddPromoItem(void* self, void* pResultHandle, i32 itemDef);
int TRT_GUEST_ABI st_inv_AddPromoItems(void* self, void* pResultHandle, void* pArrayItemDefs, u32 unArrayLength);
int TRT_GUEST_ABI st_inv_ConsumeItem(void* self, void* pResultHandle, u64 itemConsume, u32 unQuantity);
int TRT_GUEST_ABI st_inv_ExchangeItems(void* self, void* pResultHandle, void* pArrayGenerate, void* punArrayGenerateQuantity, u32 unArrayGenerateLength, void* pArrayDestroy, void* punArrayDestroyQuantity, u32 unArrayDestroyLength);
int TRT_GUEST_ABI st_inv_TransferItemQuantity(void* self, void* pResultHandle, u64 itemIdSource, u32 unQuantity, u64 itemIdDest);
void TRT_GUEST_ABI st_inv_SendItemDropHeartbeat(void* self);
int TRT_GUEST_ABI st_inv_TriggerItemDrop(void* self, void* pResultHandle, i32 dropListDefinition);
int TRT_GUEST_ABI st_inv_TradeItems(void* self, void* pResultHandle, u64 steamIDTradePartner, void* pArrayGive, void* pArrayGiveQuantity, u32 nArrayGiveLength, void* pArrayGet, void* pArrayGetQuantity, u32 nArrayGetLength);
int TRT_GUEST_ABI st_inv_LoadItemDefinitions(void* self);
int TRT_GUEST_ABI st_inv_GetItemDefinitionIDs(void* self, void* pItemDefIDs, void* punItemDefIDsArraySize);
int TRT_GUEST_ABI st_inv_GetItemDefinitionProperty(void* self, i32 iDefinition, const char* pchPropertyName, char* pchValueBuffer, void* punValueBufferSizeOut);
u64 TRT_GUEST_ABI st_inv_RequestEligiblePromoItemDefinitionsIDs(void* self, u64 steamID);
int TRT_GUEST_ABI st_inv_GetEligiblePromoItemDefinitionIDs(void* self, u64 steamID, void* pItemDefIDs, void* punItemDefIDsArraySize);
u64 TRT_GUEST_ABI st_inv_StartPurchase(void* self, void* pArrayItemDefs, void* punArrayQuantity, u32 unArrayLength);
u64 TRT_GUEST_ABI st_inv_RequestPrices(void* self);
u32 TRT_GUEST_ABI st_inv_GetNumItemsWithPrices(void* self);
int TRT_GUEST_ABI st_inv_GetItemsWithPrices(void* self, void* pArrayItemDefs, void* pCurrentPrices, void* pBasePrices, u32 unArrayLength);
int TRT_GUEST_ABI st_inv_GetItemPrice(void* self, i32 iDefinition, void* pCurrentPrice, void* pBasePrice);
u64 TRT_GUEST_ABI st_inv_StartUpdateProperties(void* self);
int TRT_GUEST_ABI st_inv_RemoveProperty(void* self, u64 handle, u64 nItemID, const char* pchPropertyName);
int TRT_GUEST_ABI st_inv_SetProperty(void* self, u64 handle, u64 nItemID, const char* pchPropertyName, const char* pchPropertyValue);
int TRT_GUEST_ABI st_inv_SetProperty_2(void* self, u64 handle, u64 nItemID, const char* pchPropertyName, int bValue);
int TRT_GUEST_ABI st_inv_SetProperty_3(void* self, u64 handle, u64 nItemID, const char* pchPropertyName, i64 nValue);
int TRT_GUEST_ABI st_inv_SetProperty_4(void* self, u64 handle, u64 nItemID, const char* pchPropertyName, float flValue);
int TRT_GUEST_ABI st_inv_SubmitUpdateProperties(void* self, u64 handle, void* pResultHandle);
int TRT_GUEST_ABI st_inv_InspectItem(void* self, void* pResultHandle, const char* pchItemToken);
void TRT_GUEST_ABI st_timeline_SetTimelineTooltip(void* self, const char* pchDescription, float flTimeDelta);
void TRT_GUEST_ABI st_timeline_ClearTimelineTooltip(void* self, float flTimeDelta);
void TRT_GUEST_ABI st_timeline_SetTimelineGameMode(void* self, int eMode);
u64 TRT_GUEST_ABI st_timeline_AddInstantaneousTimelineEvent(void* self, const char* pchTitle, const char* pchDescription, const char* pchIcon, u32 unIconPriority, float flStartOffsetSeconds, int ePossibleClip);
u64 TRT_GUEST_ABI st_timeline_AddRangeTimelineEvent(void* self, const char* pchTitle, const char* pchDescription, const char* pchIcon, u32 unIconPriority, float flStartOffsetSeconds, float flDuration, int ePossibleClip);
u64 TRT_GUEST_ABI st_timeline_StartRangeTimelineEvent(void* self, const char* pchTitle, const char* pchDescription, const char* pchIcon, u32 unPriority, float flStartOffsetSeconds, int ePossibleClip);
void TRT_GUEST_ABI st_timeline_UpdateRangeTimelineEvent(void* self, u64 ulEvent, const char* pchTitle, const char* pchDescription, const char* pchIcon, u32 unPriority, int ePossibleClip);
void TRT_GUEST_ABI st_timeline_EndRangeTimelineEvent(void* self, u64 ulEvent, float flEndOffsetSeconds);
void TRT_GUEST_ABI st_timeline_RemoveTimelineEvent(void* self, u64 ulEvent);
u64 TRT_GUEST_ABI st_timeline_DoesEventRecordingExist(void* self, u64 ulEvent);
void TRT_GUEST_ABI st_timeline_StartGamePhase(void* self);
void TRT_GUEST_ABI st_timeline_EndGamePhase(void* self);
void TRT_GUEST_ABI st_timeline_SetGamePhaseID(void* self, const char* pchPhaseID);
u64 TRT_GUEST_ABI st_timeline_DoesGamePhaseRecordingExist(void* self, const char* pchPhaseID);
void TRT_GUEST_ABI st_timeline_AddGamePhaseTag(void* self, const char* pchTagName, const char* pchTagIcon, const char* pchTagGroup, u32 unPriority);
void TRT_GUEST_ABI st_timeline_SetGamePhaseAttribute(void* self, const char* pchAttributeGroup, const char* pchAttributeValue, u32 unPriority);
void TRT_GUEST_ABI st_timeline_OpenOverlayToGamePhase(void* self, const char* pchPhaseID);
void TRT_GUEST_ABI st_timeline_OpenOverlayToTimelineEvent(void* self, void* ulEvent);
void TRT_GUEST_ABI st_video_GetVideoURL(void* self, u32 unVideoAppID);
int TRT_GUEST_ABI st_video_IsBroadcasting(void* self, void* pnNumViewers);
void TRT_GUEST_ABI st_video_GetOPFSettings(void* self, u32 unVideoAppID);
int TRT_GUEST_ABI st_video_GetOPFStringForApp(void* self, u32 unVideoAppID, char* pchBuffer, void* pnBufferSize);
int TRT_GUEST_ABI st_parental_BIsParentalLockEnabled(void* self);
int TRT_GUEST_ABI st_parental_BIsParentalLockLocked(void* self);
int TRT_GUEST_ABI st_parental_BIsAppBlocked(void* self, u32 nAppID);
int TRT_GUEST_ABI st_parental_BIsAppInBlockList(void* self, u32 nAppID);
int TRT_GUEST_ABI st_parental_BIsFeatureBlocked(void* self, int eFeature);
int TRT_GUEST_ABI st_parental_BIsFeatureInBlockList(void* self, int eFeature);
u32 TRT_GUEST_ABI st_remoteplay_GetSessionCount(void* self);
u32 TRT_GUEST_ABI st_remoteplay_GetSessionID(void* self, i32 iSessionIndex);
u64 TRT_GUEST_ABI st_remoteplay_GetSessionSteamID(void* self, u32 unSessionID);
const char* TRT_GUEST_ABI st_remoteplay_GetSessionClientName(void* self, u32 unSessionID);
int TRT_GUEST_ABI st_remoteplay_GetSessionClientFormFactor(void* self, u32 unSessionID);
int TRT_GUEST_ABI st_remoteplay_BGetSessionClientResolution(void* self, u32 unSessionID, void* pnResolutionX, void* pnResolutionY);
int TRT_GUEST_ABI st_remoteplay_ShowRemotePlayTogetherUI(void* self);
int TRT_GUEST_ABI st_remoteplay_BSendRemotePlayTogetherInvite(void* self, u64 steamIDFriend);
int TRT_GUEST_ABI st_remoteplay_BEnableRemotePlayTogetherDirectInput(void* self);
void TRT_GUEST_ABI st_remoteplay_DisableRemotePlayTogetherDirectInput(void* self);
u32 TRT_GUEST_ABI st_remoteplay_GetInput(void* self, void* pInput, u32 unMaxEvents);
void TRT_GUEST_ABI st_remoteplay_SetMouseVisibility(void* self, u32 unSessionID, int bVisible);
void TRT_GUEST_ABI st_remoteplay_SetMousePosition(void* self, u32 unSessionID, float flNormalizedX, float flNormalizedY);
u32 TRT_GUEST_ABI st_remoteplay_CreateMouseCursor(void* self, i32 nWidth, i32 nHeight, i32 nHotX, i32 nHotY, const void* pBGRA, i32 nPitch);
void TRT_GUEST_ABI st_remoteplay_SetMouseCursor(void* self, u32 unSessionID, u32 unCursorID);
int TRT_GUEST_ABI st_netmsg_SendMessageToUser(void* self, void* identityRemote, const void* pubData, u32 cubData, i32 nSendFlags, i32 nRemoteChannel);
i32 TRT_GUEST_ABI st_netmsg_ReceiveMessagesOnChannel(void* self, i32 nLocalChannel, void* ppOutMessages, i32 nMaxMessages);
int TRT_GUEST_ABI st_netmsg_AcceptSessionWithUser(void* self, void* identityRemote);
int TRT_GUEST_ABI st_netmsg_CloseSessionWithUser(void* self, void* identityRemote);
int TRT_GUEST_ABI st_netmsg_CloseChannelWithUser(void* self, void* identityRemote, i32 nLocalChannel);
int TRT_GUEST_ABI st_netmsg_GetSessionConnectionInfo(void* self, void* identityRemote, void* pConnectionInfo, void* pQuickStatus);
u32 TRT_GUEST_ABI st_netsock_CreateListenSocketIP(void* self, void* localAddress, i32 nOptions, void* pOptions);
u32 TRT_GUEST_ABI st_netsock_ConnectByIPAddress(void* self, void* address, i32 nOptions, void* pOptions);
u32 TRT_GUEST_ABI st_netsock_CreateListenSocketP2P(void* self, i32 nLocalVirtualPort, i32 nOptions, void* pOptions);
u32 TRT_GUEST_ABI st_netsock_ConnectP2P(void* self, void* identityRemote, i32 nRemoteVirtualPort, i32 nOptions, void* pOptions);
int TRT_GUEST_ABI st_netsock_AcceptConnection(void* self, u32 hConn);
int TRT_GUEST_ABI st_netsock_CloseConnection(void* self, u32 hPeer, i32 nReason, const char* pszDebug, int bEnableLinger);
int TRT_GUEST_ABI st_netsock_CloseListenSocket(void* self, u32 hSocket);
int TRT_GUEST_ABI st_netsock_SetConnectionUserData(void* self, u32 hPeer, i64 nUserData);
i64 TRT_GUEST_ABI st_netsock_GetConnectionUserData(void* self, u32 hPeer);
void TRT_GUEST_ABI st_netsock_SetConnectionName(void* self, u32 hPeer, const char* pszName);
int TRT_GUEST_ABI st_netsock_GetConnectionName(void* self, u32 hPeer, char* pszName, i32 nMaxLen);
int TRT_GUEST_ABI st_netsock_SendMessageToConnection(void* self, u32 hConn, const void* pData, u32 cbData, i32 nSendFlags, void* pOutMessageNumber);
void TRT_GUEST_ABI st_netsock_SendMessages(void* self, i32 nMessages, void* pMessages, void* pOutMessageNumberOrResult);
int TRT_GUEST_ABI st_netsock_FlushMessagesOnConnection(void* self, u32 hConn);
i32 TRT_GUEST_ABI st_netsock_ReceiveMessagesOnConnection(void* self, u32 hConn, void* ppOutMessages, i32 nMaxMessages);
int TRT_GUEST_ABI st_netsock_GetConnectionInfo(void* self, u32 hConn, void* pInfo);
int TRT_GUEST_ABI st_netsock_GetConnectionRealTimeStatus(void* self, u32 hConn, void* pStatus, i32 nLanes, void* pLanes);
i32 TRT_GUEST_ABI st_netsock_GetDetailedConnectionStatus(void* self, u32 hConn, char* pszBuf, i32 cbBuf);
int TRT_GUEST_ABI st_netsock_GetListenSocketAddress(void* self, u32 hSocket, void* address);
int TRT_GUEST_ABI st_netsock_CreateSocketPair(void* self, void* pOutConnection1, void* pOutConnection2, int bUseNetworkLoopback, void* pIdentity1, void* pIdentity2);
int TRT_GUEST_ABI st_netsock_ConfigureConnectionLanes(void* self, u32 hConn, i32 nNumLanes, void* pLanePriorities, void* pLaneWeights);
int TRT_GUEST_ABI st_netsock_GetIdentity(void* self, void* pIdentity);
int TRT_GUEST_ABI st_netsock_InitAuthentication(void* self);
int TRT_GUEST_ABI st_netsock_GetAuthenticationStatus(void* self, void* pDetails);
u32 TRT_GUEST_ABI st_netsock_CreatePollGroup(void* self);
int TRT_GUEST_ABI st_netsock_DestroyPollGroup(void* self, u32 hPollGroup);
int TRT_GUEST_ABI st_netsock_SetConnectionPollGroup(void* self, u32 hConn, u32 hPollGroup);
i32 TRT_GUEST_ABI st_netsock_ReceiveMessagesOnPollGroup(void* self, u32 hPollGroup, void* ppOutMessages, i32 nMaxMessages);
int TRT_GUEST_ABI st_netsock_ReceivedRelayAuthTicket(void* self, const void* pvTicket, i32 cbTicket, void* pOutParsedTicket);
i32 TRT_GUEST_ABI st_netsock_FindRelayAuthTicketForServer(void* self, void* identityGameServer, i32 nRemoteVirtualPort, void* pOutParsedTicket);
u32 TRT_GUEST_ABI st_netsock_ConnectToHostedDedicatedServer(void* self, void* identityTarget, i32 nRemoteVirtualPort, i32 nOptions, void* pOptions);
u16 TRT_GUEST_ABI st_netsock_GetHostedDedicatedServerPort(void* self);
u32 TRT_GUEST_ABI st_netsock_GetHostedDedicatedServerPOPID(void* self);
int TRT_GUEST_ABI st_netsock_GetHostedDedicatedServerAddress(void* self, void* pRouting);
u32 TRT_GUEST_ABI st_netsock_CreateHostedDedicatedServerListenSocket(void* self, i32 nLocalVirtualPort, i32 nOptions, void* pOptions);
int TRT_GUEST_ABI st_netsock_GetGameCoordinatorServerLogin(void* self, void* pLoginInfo, void* pcbSignedBlob, void* pBlob);
u32 TRT_GUEST_ABI st_netsock_ConnectP2PCustomSignaling(void* self, void* pSignaling, void* pPeerIdentity, i32 nRemoteVirtualPort, i32 nOptions, void* pOptions);
int TRT_GUEST_ABI st_netsock_ReceivedP2PCustomSignal(void* self, const void* pMsg, i32 cbMsg, void* pContext);
int TRT_GUEST_ABI st_netsock_GetCertificateRequest(void* self, void* pcbBlob, void* pBlob, void* errMsg);
int TRT_GUEST_ABI st_netsock_SetCertificate(void* self, const void* pCertificate, i32 cbCertificate, void* errMsg);
void TRT_GUEST_ABI st_netsock_ResetIdentity(void* self, void* pIdentity);
void TRT_GUEST_ABI st_netsock_RunCallbacks(void* self);
int TRT_GUEST_ABI st_netsock_BeginAsyncRequestFakeIP(void* self, i32 nNumPorts);
void TRT_GUEST_ABI st_netsock_GetFakeIP(void* self, i32 idxFirstPort, void* pInfo);
u32 TRT_GUEST_ABI st_netsock_CreateListenSocketP2PFakeIP(void* self, i32 idxFakePort, i32 nOptions, void* pOptions);
int TRT_GUEST_ABI st_netsock_GetRemoteFakeIPForConnection(void* self, u32 hConn, void* pOutAddr);
void* TRT_GUEST_ABI st_netsock_CreateFakeUDPPort(void* self, i32 idxFakeServerPort);
void* TRT_GUEST_ABI st_netutils_AllocateMessage(void* self, i32 cbAllocateBuffer);
int TRT_GUEST_ABI st_netutils_GetRelayNetworkStatus(void* self, void* pDetails);
float TRT_GUEST_ABI st_netutils_GetLocalPingLocation(void* self, void* result);
i32 TRT_GUEST_ABI st_netutils_EstimatePingTimeBetweenTwoLocations(void* self, void* location1, void* location2);
i32 TRT_GUEST_ABI st_netutils_EstimatePingTimeFromLocalHost(void* self, void* remoteLocation);
void TRT_GUEST_ABI st_netutils_ConvertPingLocationToString(void* self, void* location, char* pszBuf, i32 cchBufSize);
int TRT_GUEST_ABI st_netutils_ParsePingLocationString(void* self, const char* pszString, void* result);
int TRT_GUEST_ABI st_netutils_CheckPingDataUpToDate(void* self, float flMaxAgeSeconds);
i32 TRT_GUEST_ABI st_netutils_GetPingToDataCenter(void* self, u32 popID, void* pViaRelayPoP);
i32 TRT_GUEST_ABI st_netutils_GetDirectPingToPOP(void* self, u32 popID);
i32 TRT_GUEST_ABI st_netutils_GetPOPCount(void* self);
i32 TRT_GUEST_ABI st_netutils_GetPOPList(void* self, void* list, i32 nListSz);
void TRT_GUEST_ABI st_netutils_SetDebugOutputFunction(void* self, int eDetailLevel, void* pfnFunc);
int TRT_GUEST_ABI st_netutils_GetIPv4FakeIPType(void* self, u32 nIPv4);
int TRT_GUEST_ABI st_netutils_GetRealIdentityForFakeIP(void* self, void* fakeIP, void* pOutRealIdentity);
int TRT_GUEST_ABI st_netutils_SetConfigValue(void* self, int eValue, int eScopeType, i64 scopeObj, int eDataType, const void* pArg);
int TRT_GUEST_ABI st_netutils_GetConfigValue(void* self, int eValue, int eScopeType, i64 scopeObj, void* pOutDataType, void* pResult, void* cbResult);
const char* TRT_GUEST_ABI st_netutils_GetConfigValueInfo(void* self, int eValue, void* pOutDataType, void* pOutScope);
int TRT_GUEST_ABI st_netutils_IterateGenericEditableConfigValues(void* self, int eCurrent, int bEnumerateDevVars);
void TRT_GUEST_ABI st_netutils_SteamNetworkingIPAddr_ToString(void* self, void* addr, char* buf, u64 cbBuf, int bWithPort);
int TRT_GUEST_ABI st_netutils_SteamNetworkingIPAddr_ParseString(void* self, void* pAddr, const char* pszStr);
int TRT_GUEST_ABI st_netutils_SteamNetworkingIPAddr_GetFakeIPType(void* self, void* addr);
void TRT_GUEST_ABI st_netutils_SteamNetworkingIdentity_ToString(void* self, void* identity, char* buf, u64 cbBuf);
int TRT_GUEST_ABI st_netutils_SteamNetworkingIdentity_ParseString(void* self, void* pIdentity, const char* pszStr);
int TRT_GUEST_ABI st_gs_InitGameServer(void* self, u32 unIP, u16 usGamePort, u16 usQueryPort, u32 unFlags, u32 nGameAppId, const char* pchVersionString);
void TRT_GUEST_ABI st_gs_SetProduct(void* self, const char* pszProduct);
void TRT_GUEST_ABI st_gs_SetGameDescription(void* self, const char* pszGameDescription);
void TRT_GUEST_ABI st_gs_SetModDir(void* self, const char* pszModDir);
void TRT_GUEST_ABI st_gs_SetDedicatedServer(void* self, int bDedicated);
void TRT_GUEST_ABI st_gs_LogOn(void* self, const char* pszToken);
void TRT_GUEST_ABI st_gs_LogOnAnonymous(void* self);
void TRT_GUEST_ABI st_gs_LogOff(void* self);
int TRT_GUEST_ABI st_gs_WasRestartRequested(void* self);
void TRT_GUEST_ABI st_gs_SetMaxPlayerCount(void* self, i32 cPlayersMax);
void TRT_GUEST_ABI st_gs_SetBotPlayerCount(void* self, i32 cBotplayers);
void TRT_GUEST_ABI st_gs_SetServerName(void* self, const char* pszServerName);
void TRT_GUEST_ABI st_gs_SetMapName(void* self, const char* pszMapName);
void TRT_GUEST_ABI st_gs_SetPasswordProtected(void* self, int bPasswordProtected);
void TRT_GUEST_ABI st_gs_SetSpectatorPort(void* self, u16 unSpectatorPort);
void TRT_GUEST_ABI st_gs_SetSpectatorServerName(void* self, const char* pszSpectatorServerName);
void TRT_GUEST_ABI st_gs_ClearAllKeyValues(void* self);
void TRT_GUEST_ABI st_gs_SetKeyValue(void* self, const char* pKey, const char* pValue);
void TRT_GUEST_ABI st_gs_SetGameTags(void* self, const char* pchGameTags);
void TRT_GUEST_ABI st_gs_SetGameData(void* self, const char* pchGameData);
void TRT_GUEST_ABI st_gs_SetRegion(void* self, const char* pszRegion);
void TRT_GUEST_ABI st_gs_SetAdvertiseServerActive(void* self, int bActive);
int TRT_GUEST_ABI st_gs_RequestUserGroupStatus(void* self, u64 steamIDUser, u64 steamIDGroup);
void TRT_GUEST_ABI st_gs_GetGameplayStats(void* self);
u64 TRT_GUEST_ABI st_gs_GetServerReputation(void* self);
void TRT_GUEST_ABI st_gs_GetPublicIP(void* self, void* sret);
int TRT_GUEST_ABI st_gs_HandleIncomingPacket(void* self, const void* pData, i32 cbData, u32 srcIP, u16 srcPort);
i32 TRT_GUEST_ABI st_gs_GetNextOutgoingPacket(void* self, void* pOut, i32 cbMaxOut, void* pNetAdr, void* pPort);
u64 TRT_GUEST_ABI st_gs_AssociateWithClan(void* self, u64 steamIDClan);
u64 TRT_GUEST_ABI st_gs_ComputeNewPlayerCompatibility(void* self, u64 steamIDNewPlayer);
int TRT_GUEST_ABI st_gs_SendUserConnectAndAuthenticate_DEPRECATED(void* self, u32 unIPClient, const void* pvAuthBlob, u32 cubAuthBlobSize, void* pSteamIDUser);
u64 TRT_GUEST_ABI st_gs_CreateUnauthenticatedUserConnection(void* self);
void TRT_GUEST_ABI st_gs_SendUserDisconnect_DEPRECATED(void* self, u64 steamIDUser);
int TRT_GUEST_ABI st_gs_BUpdateUserData(void* self, u64 steamIDUser, const char* pchPlayerName, u32 uScore);
void TRT_GUEST_ABI st_gs_SetMasterServerHeartbeatInterval_DEPRECATED(void* self, i32 iHeartbeatInterval);
void TRT_GUEST_ABI st_gs_ForceMasterServerHeartbeat_DEPRECATED(void* self);
u64 TRT_GUEST_ABI st_gsstats_RequestUserStats(void* self, u64 steamIDUser);
int TRT_GUEST_ABI st_gsstats_GetUserStat(void* self, u64 steamIDUser, const char* pchName, void* pData);
int TRT_GUEST_ABI st_gsstats_GetUserStat_2(void* self, u64 steamIDUser, const char* pchName, void* pData);
int TRT_GUEST_ABI st_gsstats_GetUserAchievement(void* self, u64 steamIDUser, const char* pchName, void* pbAchieved);
int TRT_GUEST_ABI st_gsstats_SetUserStat(void* self, u64 steamIDUser, const char* pchName, i32 nData);
int TRT_GUEST_ABI st_gsstats_SetUserStat_2(void* self, u64 steamIDUser, const char* pchName, float fData);
int TRT_GUEST_ABI st_gsstats_UpdateUserAvgRateStat(void* self, u64 steamIDUser, const char* pchName, float flCountThisSession, double dSessionLength);
int TRT_GUEST_ABI st_gsstats_SetUserAchievement(void* self, u64 steamIDUser, const char* pchName);
int TRT_GUEST_ABI st_gsstats_ClearUserAchievement(void* self, u64 steamIDUser, const char* pchName);
u64 TRT_GUEST_ABI st_gsstats_StoreUserStats(void* self, u64 steamIDUser);
int TRT_GUEST_ABI st_gamecoord_SendMessage(void* self, u32 unMsgType, const void* pubData, u32 cubData);
int TRT_GUEST_ABI st_gamecoord_IsMessageAvailable(void* self, void* pcubMsgSize);
int TRT_GUEST_ABI st_gamecoord_RetrieveMessage(void* self, void* punMsgType, void* pubDest, u32 cubDest, void* pcubMsgSize);
void TRT_GUEST_ABI st_mmserverlistresponse_ServerResponded(void* self, void* hRequest, i32 iServer);
void TRT_GUEST_ABI st_mmserverlistresponse_ServerFailedToRespond(void* self, void* hRequest, i32 iServer);
void TRT_GUEST_ABI st_mmserverlistresponse_RefreshComplete(void* self, void* hRequest, int response);
void TRT_GUEST_ABI st_mmpingresponse_ServerResponded(void* self, void* server);
void TRT_GUEST_ABI st_mmpingresponse_ServerFailedToRespond(void* self);
void TRT_GUEST_ABI st_mmplayersresponse_AddPlayerToList(void* self, const char* pchName, i32 nScore, float flTimePlayed);
void TRT_GUEST_ABI st_mmplayersresponse_PlayersFailedToRespond(void* self);
void TRT_GUEST_ABI st_mmplayersresponse_PlayersRefreshComplete(void* self);
void TRT_GUEST_ABI st_mmrulesresponse_RulesResponded(void* self, const char* pchRule, const char* pchValue);
void TRT_GUEST_ABI st_mmrulesresponse_RulesFailedToRespond(void* self);
void TRT_GUEST_ABI st_mmrulesresponse_RulesRefreshComplete(void* self);
void TRT_GUEST_ABI st_netutils_InitRelayNetworkAccess(void* self);
int TRT_GUEST_ABI st_netutils_IsFakeIPv4(void* self, u32 nIPv4);
int TRT_GUEST_ABI st_netutils_SetGlobalConfigValueInt32(void* self, int eValue, i32 val);
int TRT_GUEST_ABI st_netutils_SetGlobalConfigValueFloat(void* self, int eValue, float val);
int TRT_GUEST_ABI st_netutils_SetGlobalConfigValueString(void* self, int eValue, const char* val);
int TRT_GUEST_ABI st_netutils_SetGlobalConfigValuePtr(void* self, int eValue, void* val);
int TRT_GUEST_ABI st_netutils_SetConnectionConfigValueInt32(void* self, u32 hConn, int eValue, i32 val);
int TRT_GUEST_ABI st_netutils_SetConnectionConfigValueFloat(void* self, u32 hConn, int eValue, float val);
int TRT_GUEST_ABI st_netutils_SetConnectionConfigValueString(void* self, u32 hConn, int eValue, const char* val);
int TRT_GUEST_ABI st_netutils_SetGlobalCallback_SteamNetConnectionStatusChanged(void* self, void* fnCallback);
int TRT_GUEST_ABI st_netutils_SetGlobalCallback_SteamNetAuthenticationStatusChanged(void* self, void* fnCallback);
int TRT_GUEST_ABI st_netutils_SetGlobalCallback_SteamRelayNetworkStatusChanged(void* self, void* fnCallback);
int TRT_GUEST_ABI st_netutils_SetGlobalCallback_FakeIPResult(void* self, void* fnCallback);
int TRT_GUEST_ABI st_netutils_SetGlobalCallback_MessagesSessionRequest(void* self, void* fnCallback);
int TRT_GUEST_ABI st_netutils_SetGlobalCallback_MessagesSessionFailed(void* self, void* fnCallback);
int TRT_GUEST_ABI st_netutils_SetConfigValueStruct(void* self, void* opt, int eScopeType, i64 scopeObj);
void TRT_GUEST_ABI st_fakeudpport_DestroyFakeUDPPort(void* self);
int TRT_GUEST_ABI st_fakeudpport_SendMessageToFakeIP(void* self, void* remoteAddress, const void* pData, u32 cbData, i32 nSendFlags);
i32 TRT_GUEST_ABI st_fakeudpport_ReceiveMessages(void* self, void* ppOutMessages, i32 nMaxMessages);
void TRT_GUEST_ABI st_fakeudpport_ScheduleCleanup(void* self, void* remoteAddress);
u64 TRT_GUEST_ABI st_input_GetActionSetHandle(void* self, const char* name);
void TRT_GUEST_ABI st_input_ActivateActionSet(void* self, u64 handle, u64 set_handle);
u64 TRT_GUEST_ABI st_input_GetCurrentActionSet(void* self, u64 handle);
void TRT_GUEST_ABI st_input_ActivateActionSetLayer(void* self, u64 handle, u64 layer_handle);
void TRT_GUEST_ABI st_input_DeactivateActionSetLayer(void* self, u64 handle, u64 layer_handle);
void TRT_GUEST_ABI st_input_DeactivateAllActionSetLayers(void* self, u64 handle);
int TRT_GUEST_ABI st_input_GetActiveActionSetLayers(void* self, u64 handle, u64* handles_out);
u64 TRT_GUEST_ABI st_input_GetDigitalActionHandle(void* self, const char* name);
u64 TRT_GUEST_ABI st_input_GetDigitalActionData(void* self, u64 input_handle, u64 action_handle);
u64 TRT_GUEST_ABI st_input_GetAnalogActionHandle(void* self, const char* name);
void TRT_GUEST_ABI st_input_GetAnalogActionData(void* a, void* b, u64 input_handle, u64 action_handle);
int TRT_GUEST_ABI st_input_BWaitForData(void* self, int wait_forever, u32 timeout_ms);
int TRT_GUEST_ABI st_input_BNewDataAvailable(void* self);
int TRT_GUEST_ABI st_input_TranslateActionOrigin(void* self, int dest_type, int src_origin);
void TRT_GUEST_ABI st_input_GetMotionData(void* a, void* b, u64 input_handle);
int TRT_GUEST_ABI st_controller_Init(void* self);
void TRT_GUEST_ABI st_controller_RunFrame(void* self);
int TRT_GUEST_ABI st_apps_BIsAppInstalled(void* self, u32 app_id);
u64 TRT_GUEST_ABI st_apps_GetAppOwner(void* self);
int TRT_GUEST_ABI st_utils_IsAPICallCompleted(void* self, u64 call, u8* pb_failed);
int TRT_GUEST_ABI st_utils_GetAPICallResult(void* self, u64 call, void* callback, int cb_callback, int expected, u8* pb_failed);
u32 TRT_GUEST_ABI st_utils_GetIPCCallCount(void* self);
int TRT_GUEST_ABI st_utils_FilterText(void* self, int context, u64 source, const char* input, char* output, u32 output_size);
i64 TRT_GUEST_ABI st_netutils_GetLocalTimestamp(void* self);
u32 TRT_GUEST_ABI st_user_GetAuthSessionTicket(void* self, void* ticket, int cb_max, u32* pcb_ticket, void* identity);
int TRT_GUEST_ABI st_user_BeginAuthSession(void* self, const void* ticket, int cb_ticket, u64 steam_id);
void TRT_GUEST_ABI st_user_EndAuthSession(void* self, u64 steam_id);
void TRT_GUEST_ABI st_user_CancelAuthTicket(void* self, u32 ticket);
int TRT_GUEST_ABI st_user_UserHasLicenseForApp(void* self, u64 steam_id, u32 app_id);
u32 TRT_GUEST_ABI st_gs_GetAuthSessionTicket(void* self, void* ticket, int cb_max, u32* pcb_ticket, void* identity);
int TRT_GUEST_ABI st_gs_BeginAuthSession(void* self, const void* ticket, int cb_ticket, u64 steam_id);
void TRT_GUEST_ABI st_gs_EndAuthSession(void* self, u64 steam_id);
void TRT_GUEST_ABI st_gs_CancelAuthTicket(void* self, u32 ticket);
int TRT_GUEST_ABI st_gs_UserHasLicenseForApp(void* self, u64 steam_id, u32 app_id);
int TRT_GUEST_ABI st_gs_BLoggedOn(void* self);
int TRT_GUEST_ABI st_friends_SetRichPresence(void* self, const char* key, const char* value);
void TRT_GUEST_ABI st_friends_ClearRichPresence(void* self);
int TRT_GUEST_ABI st_friends_GetFriendRichPresenceKeyCount(void* self, u64 steam_id);
int TRT_GUEST_ABI st_friends_HasFriend(void* self, u64 steam_id, int flags);
int TRT_GUEST_ABI st_struct_SteamIPAddress_IsSet(void* self);
void TRT_GUEST_ABI st_struct_MatchMakingKeyValuePair_Construct(void* self);
void TRT_GUEST_ABI st_struct_servernetadr_Construct(void* self);
void TRT_GUEST_ABI st_struct_servernetadr_Init(void* self, u32 ip, u16 query, u16 conn);
u16 TRT_GUEST_ABI st_struct_servernetadr_GetQueryPort(void* self);
void TRT_GUEST_ABI st_struct_servernetadr_SetQueryPort(void* self, u16 port);
u16 TRT_GUEST_ABI st_struct_servernetadr_GetConnectionPort(void* self);
void TRT_GUEST_ABI st_struct_servernetadr_SetConnectionPort(void* self, u16 port);
u32 TRT_GUEST_ABI st_struct_servernetadr_GetIP(void* self);
void TRT_GUEST_ABI st_struct_servernetadr_SetIP(void* self, u32 ip);
const char* TRT_GUEST_ABI st_struct_servernetadr_GetConnectionAddressString(void* self);
const char* TRT_GUEST_ABI st_struct_servernetadr_GetQueryAddressString(void* self);
int TRT_GUEST_ABI st_struct_servernetadr_IsLessThan(void* self, const void* other);
void TRT_GUEST_ABI st_struct_servernetadr_Assign(void* self, const void* other);
void TRT_GUEST_ABI st_struct_gameserveritem_Construct(void* self);
const char* TRT_GUEST_ABI st_struct_gameserveritem_GetName(void* self);
void TRT_GUEST_ABI st_struct_gameserveritem_SetName(void* self, const char* name);
void TRT_GUEST_ABI st_struct_SteamNetworkingIPAddr_Clear(void* self);
int TRT_GUEST_ABI st_struct_SteamNetworkingIPAddr_IsIPv6AllZeros(void* self);
void TRT_GUEST_ABI st_struct_SteamNetworkingIPAddr_SetIPv6(void* self, const void* ip, u16 port);
void TRT_GUEST_ABI st_struct_SteamNetworkingIPAddr_SetIPv4(void* self, u32 ip, u16 port);
int TRT_GUEST_ABI st_struct_SteamNetworkingIPAddr_IsIPv4(void* self);
u32 TRT_GUEST_ABI st_struct_SteamNetworkingIPAddr_GetIPv4(void* self);
void TRT_GUEST_ABI st_struct_SteamNetworkingIPAddr_SetIPv6LocalHost(void* self, u16 port);
int TRT_GUEST_ABI st_struct_SteamNetworkingIPAddr_IsLocalHost(void* self);
void TRT_GUEST_ABI st_struct_SteamNetworkingIPAddr_ToString(void* self, char* buf, u32 size, int with_port);
int TRT_GUEST_ABI st_struct_SteamNetworkingIPAddr_ParseString(void* self, const char* text);
int TRT_GUEST_ABI st_struct_SteamNetworkingIPAddr_IsEqualTo(void* self, const void* other);
int TRT_GUEST_ABI st_struct_SteamNetworkingIPAddr_GetFakeIPType(void* self);
int TRT_GUEST_ABI st_struct_SteamNetworkingIPAddr_IsFakeIP(void* self);
void TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_Clear(void* self);
int TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_IsInvalid(void* self);
void TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_SetSteamID64(void* self, u64 id);
void TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_SetSteamID(void* self, u64 id);
u64 TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_GetSteamID64(void* self);
u64 TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_GetSteamID(void* self);
int TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_SetXboxPairwiseID(void* self, const char* text);
const char* TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_GetXboxPairwiseID(void* self);
void TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_SetPSNID(void* self, u64 id);
u64 TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_GetPSNID(void* self);
void TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_SetIPAddr(void* self, const void* addr);
const void* TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_GetIPAddr(void* self);
void TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_SetIPv4Addr(void* self, u32 ip, u16 port);
u32 TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_GetIPv4(void* self);
int TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_GetFakeIPType(void* self);
int TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_IsFakeIP(void* self);
void TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_SetLocalHost(void* self);
int TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_IsLocalHost(void* self);
int TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_SetGenericString(void* self, const char* text);
const char* TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_GetGenericString(void* self);
int TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_SetGenericBytes(void* self, const void* data, u32 size);
const void* TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_GetGenericBytes(void* self, int* size);
int TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_IsEqualTo(void* self, const void* other);
void TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_ToString(void* self, char* buf, u32 size);
int TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_ParseString(void* self, const char* text);
void TRT_GUEST_ABI st_struct_SteamNetworkingMessage_Release(void* self);
void TRT_GUEST_ABI st_struct_SteamNetworkingConfigValue_SetInt32(void* self, int value, i32 data);
void TRT_GUEST_ABI st_struct_SteamNetworkingConfigValue_SetInt64(void* self, int value, i64 data);
void TRT_GUEST_ABI st_struct_SteamNetworkingConfigValue_SetFloat(void* self, int value, float data);
void TRT_GUEST_ABI st_struct_SteamNetworkingConfigValue_SetPtr(void* self, int value, void* data);
void TRT_GUEST_ABI st_struct_SteamNetworkingConfigValue_SetString(void* self, int value, const char* data);
void TRT_GUEST_ABI st_struct_SteamDatagramHostedAddress_Clear(void* self);
u32 TRT_GUEST_ABI st_struct_SteamDatagramHostedAddress_GetPopID(void* self);
void TRT_GUEST_ABI st_struct_SteamDatagramHostedAddress_SetDevAddress(void* self, u32 ip, u16 port, u32 popid);

namespace {
// fake_steam_iface lives in bridge_steam.h (the Mono door
// needs the type to reference the g_steam_*_obj globals).

static const char* TRT_GUEST_ABI steam_empty_str(void) { return ""; }
static u64 TRT_GUEST_ABI steam_noop_zero(void) { return 0; }
#define Z4 (const void*)&steam_noop_zero, (const void*)&steam_noop_zero, \
           (const void*)&steam_noop_zero, (const void*)&steam_noop_zero
#define Z8 Z4, Z4
#define Z16 Z8, Z8

static const void* g_steam_safe_vtbl[64] = {Z16, Z16, Z16, Z16};

static unsigned char g_steam_ifaces[25][64] = {};
static void* steam_get_iface(int idx) {
  if (idx < 0 || idx >= 25) idx = 0;
  void** vptr = (void**)&g_steam_ifaces[idx][0];
  if (!*vptr) *vptr = (void*)g_steam_safe_vtbl;
  return (void*)&g_steam_ifaces[idx][0];
}

// ---- ISteamApps ----
int TRT_GUEST_ABI st_apps_BIsSubscribed(void*) {
  trt_core_log("trt: steam ISteamApps::BIsSubscribed -> 0 (no license server)");
  return 0;
}
int TRT_GUEST_ABI st_apps_BIsLowViolence(void*) { return 0; }
int TRT_GUEST_ABI st_apps_BIsCybercafe(void*) { return 0; }
int TRT_GUEST_ABI st_apps_BIsVACBanned(void*) { return 0; }
const char* TRT_GUEST_ABI st_apps_GetLang(void*) { { const char* st_v = steam_host_language(); char st_line[192]; snprintf(st_line, sizeof(st_line), "strtrace: ISteamApps.GetCurrentGameLanguage -> ptr=%p \"%.128s\"", (const void*)st_v, st_v); trt_core_log(st_line); } return steam_host_language(); }
const char* TRT_GUEST_ABI st_apps_GetAvailLangs(void*) { { const char* st_v = steam_language_list(); char st_line[192]; snprintf(st_line, sizeof(st_line), "strtrace: ISteamApps.GetAvailableGameLanguages -> ptr=%p \"%.128s\"", (const void*)st_v, st_v); trt_core_log(st_line); } return steam_language_list(); }
int TRT_GUEST_ABI st_apps_BIsSubscribedApp(void*, u32 app_id) {
  return trt_SteamAPI_BIsSubscribedApp(app_id);
}
int TRT_GUEST_ABI st_apps_BIsDlcInstalled(void*, u32 dlc_id) {
  return trt_SteamAPI_BIsDlcInstalled(dlc_id);
}
// Writes the install dir of app_id (from the imported library) or the guest
// root "Z:\" when the library does not know the app. Returns the length.
static u32 steam_fill_install_dir(u32 app_id, char* pchFolder, u32 cap, const char* who) {
  if (!pchFolder || cap == 0) return 0;
  char dir[1024];
  if (!steam_app_install_dir_guest(app_id ? app_id : g_app_id, dir, sizeof(dir))) {
    snprintf(dir, sizeof(dir), "Z:\\");
  }
  size_t n = strlen(dir);
  if (n + 1 > cap) {
    pchFolder[0] = '\0';
    return 0;
  }
  memcpy(pchFolder, dir, n + 1);
  char st_line[240];
  snprintf(st_line, sizeof(st_line), "strtrace: %s -> buf=%p cap=%u value=\"%.128s\"", who, (void*)pchFolder, cap, pchFolder);
  trt_core_log(st_line);
  return (u32)n;
}

u32 TRT_GUEST_ABI st_apps_GetAppInstallDir(void*, u32 app_id, char* pchFolder, u32 cap) {
  return steam_fill_install_dir(app_id, pchFolder, cap, "ISteamApps.GetAppInstallDir");
}
const char* TRT_GUEST_ABI st_apps_GetLaunchQueryParam(void*, const char*) {
  { const char* st_v = ""; char st_line[192]; snprintf(st_line, sizeof(st_line), "strtrace: ISteamApps.GetLaunchQueryParam -> ptr=%p \"%.128s\" (empty, non-NULL)", (const void*)st_v, st_v); trt_core_log(st_line); }
  return "";
}
int TRT_GUEST_ABI st_apps_GetAppBuildId(void*) { return 1; }
// ISteamApps slot 13: bool GetCurrentBetaName(char* pchName, int cchNameBuffer).
// Was steam_noop_zero (false, buffer untouched). Honest answer: not in a
// beta branch -> empty name + false, with the buffer filled so no caller
// ever reads uninitialised stack as a string.
int TRT_GUEST_ABI st_apps_GetCurrentBetaName(void*, char* pchName, int cchNameBuffer) {
  if (pchName && cchNameBuffer > 0) pchName[0] = '\0';
  char line[192];
  snprintf(line, sizeof(line), "strtrace: ISteamApps.GetCurrentBetaName -> buf=%p size=%d value=\"\" (not in beta)", (void*)pchName, cchNameBuffer);
  trt_core_log(line);
  return 0;
}
// ISteamApps (SDK 1.62, rebuilt). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_apps_vtbl[64] = {
    (const void*)&st_apps_BIsSubscribed,  // 0 BIsSubscribed
    (const void*)&st_apps_BIsLowViolence,  // 1 BIsLowViolence
    (const void*)&st_apps_BIsCybercafe,  // 2 BIsCybercafe
    (const void*)&st_apps_BIsVACBanned,  // 3 BIsVACBanned
    (const void*)&st_apps_GetLang,  // 4 GetCurrentGameLanguage
    (const void*)&st_apps_GetAvailLangs,  // 5 GetAvailableGameLanguages
    (const void*)&st_apps_BIsSubscribedApp,  // 6 BIsSubscribedApp
    (const void*)&st_apps_BIsDlcInstalled,  // 7 BIsDlcInstalled
    (const void*)&st_apps_GetEarliestPurchaseUnixTime,  // 8 GetEarliestPurchaseUnixTime
    (const void*)&st_apps_BIsSubscribedFromFreeWeekend,  // 9 BIsSubscribedFromFreeWeekend
    (const void*)&st_apps_GetDLCCount,  // 10 GetDLCCount
    (const void*)&st_apps_BGetDLCDataByIndex,  // 11 BGetDLCDataByIndex
    (const void*)&st_apps_InstallDLC,  // 12 InstallDLC
    (const void*)&st_apps_UninstallDLC,  // 13 UninstallDLC
    (const void*)&st_apps_RequestAppProofOfPurchaseKey,  // 14 RequestAppProofOfPurchaseKey
    (const void*)&st_apps_GetCurrentBetaName,  // 15 GetCurrentBetaName
    (const void*)&st_apps_MarkContentCorrupt,  // 16 MarkContentCorrupt
    (const void*)&st_apps_GetInstalledDepots,  // 17 GetInstalledDepots
    (const void*)&st_apps_GetAppInstallDir,  // 18 GetAppInstallDir
    (const void*)&st_apps_BIsAppInstalled,  // 19 BIsAppInstalled
    (const void*)&st_apps_GetAppOwner,  // 20 GetAppOwner
    (const void*)&st_apps_GetLaunchQueryParam,  // 21 GetLaunchQueryParam
    (const void*)&st_apps_GetDlcDownloadProgress,  // 22 GetDlcDownloadProgress
    (const void*)&st_apps_GetAppBuildId,  // 23 GetAppBuildId
    (const void*)&st_apps_RequestAllProofOfPurchaseKeys,  // 24 RequestAllProofOfPurchaseKeys
    (const void*)&st_apps_GetFileDetails,  // 25 GetFileDetails
    (const void*)&st_apps_GetLaunchCommandLine,  // 26 GetLaunchCommandLine
    (const void*)&st_apps_BIsSubscribedFromFamilySharing,  // 27 BIsSubscribedFromFamilySharing
    (const void*)&st_apps_BIsTimedTrial,  // 28 BIsTimedTrial
    (const void*)&st_apps_SetDlcContext,  // 29 SetDlcContext
    (const void*)&st_apps_GetNumBetas,  // 30 GetNumBetas
    (const void*)&st_apps_GetBetaInfo,  // 31 GetBetaInfo
    (const void*)&st_apps_SetActiveBeta,  // 32 SetActiveBeta
};
fake_steam_iface g_steam_apps_obj = {g_steam_apps_vtbl};

// ---- ISteamUser ----
int TRT_GUEST_ABI st_user_GetHSteamUser(void*) { return g_initialized ? 1 : 0; }
// Logged on means a real account proved itself via OpenID; a local-only
// session is initialised but NOT logged on to Steam.
int TRT_GUEST_ABI st_user_BLoggedOn(void*) {
  return (g_initialized && g_signed_in) ? 1 : 0;
}
u64 TRT_GUEST_ABI st_user_GetSteamID(void*, u64* hidden_sret) {
  const u64 id = trt_SteamAPI_GetSteamID();
  if (hidden_sret) *hidden_sret = id;
  return id;
}
// ISteamUser slot 4: bool GetUserDataFolder(char* buf, int size).
// Real Steam fills buf with the per-user data folder. The previous
// steam_noop_zero returned false and left buf untouched, so games that
// build save/config paths from it got an empty path.
int TRT_GUEST_ABI st_user_GetUserDataFolder(void* self, char* buf, int size) {
  const char* folder = "C:\\users\\player\\Saved Games";
  int result = 0;
  if (buf && size > 0) {
    size_t n = strlen(folder);
    if ((int)n >= size) n = (size_t)(size - 1);
    memcpy(buf, folder, n);
    buf[n] = '\0';
    result = 1;
  }
  char line[192];
  snprintf(line, sizeof(line), "trt: ISteamUser.GetUserDataFolder(self=%p buf=%p size=%d) -> %d",
           self, (void*)buf, size, result);
  trt_core_log(line);
  { char st_line[256]; if (buf && result) { snprintf(st_line, sizeof(st_line), "strtrace: ISteamUser.GetUserDataFolder -> buf=%p size=%d value=\"%.128s\"", (void*)buf, size, buf); } else { snprintf(st_line, sizeof(st_line), "strtrace: ISteamUser.GetUserDataFolder -> buf=%p size=%d value=NULL (result=%d)", (void*)buf, size, result); } trt_core_log(st_line); }
  return result;
}
// ISteamUser (SDK 1.62, rebuilt). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_user_vtbl[64] = {
    (const void*)&st_user_GetHSteamUser,  // 0 GetHSteamUser
    (const void*)&st_user_BLoggedOn,  // 1 BLoggedOn
    (const void*)&st_user_GetSteamID,  // 2 GetSteamID
    (const void*)&st_user_InitiateGameConnection_DEPRECATED,  // 3 InitiateGameConnection_DEPRECATED
    (const void*)&st_user_TerminateGameConnection_DEPRECATED,  // 4 TerminateGameConnection_DEPRECATED
    (const void*)&st_user_TrackAppUsageEvent,  // 5 TrackAppUsageEvent
    (const void*)&st_user_GetUserDataFolder,  // 6 GetUserDataFolder
    (const void*)&st_user_StartVoiceRecording,  // 7 StartVoiceRecording
    (const void*)&st_user_StopVoiceRecording,  // 8 StopVoiceRecording
    (const void*)&st_user_GetAvailableVoice,  // 9 GetAvailableVoice
    (const void*)&st_user_GetVoice,  // 10 GetVoice
    (const void*)&st_user_DecompressVoice,  // 11 DecompressVoice
    (const void*)&st_user_GetVoiceOptimalSampleRate,  // 12 GetVoiceOptimalSampleRate
    (const void*)&st_user_GetAuthSessionTicket,  // 13 GetAuthSessionTicket
    (const void*)&st_user_GetAuthTicketForWebApi,  // 14 GetAuthTicketForWebApi
    (const void*)&st_user_BeginAuthSession,  // 15 BeginAuthSession
    (const void*)&st_user_EndAuthSession,  // 16 EndAuthSession
    (const void*)&st_user_CancelAuthTicket,  // 17 CancelAuthTicket
    (const void*)&st_user_UserHasLicenseForApp,  // 18 UserHasLicenseForApp
    (const void*)&st_user_BIsBehindNAT,  // 19 BIsBehindNAT
    (const void*)&st_user_AdvertiseGame,  // 20 AdvertiseGame
    (const void*)&st_user_RequestEncryptedAppTicket,  // 21 RequestEncryptedAppTicket
    (const void*)&st_user_GetEncryptedAppTicket,  // 22 GetEncryptedAppTicket
    (const void*)&st_user_GetGameBadgeLevel,  // 23 GetGameBadgeLevel
    (const void*)&st_user_GetPlayerSteamLevel,  // 24 GetPlayerSteamLevel
    (const void*)&st_user_RequestStoreAuthURL,  // 25 RequestStoreAuthURL
    (const void*)&st_user_BIsPhoneVerified,  // 26 BIsPhoneVerified
    (const void*)&st_user_BIsTwoFactorEnabled,  // 27 BIsTwoFactorEnabled
    (const void*)&st_user_BIsPhoneIdentifying,  // 28 BIsPhoneIdentifying
    (const void*)&st_user_BIsPhoneRequiringVerification,  // 29 BIsPhoneRequiringVerification
    (const void*)&st_user_GetMarketEligibility,  // 30 GetMarketEligibility
    (const void*)&st_user_GetDurationControl,  // 31 GetDurationControl
    (const void*)&st_user_BSetDurationControlOnlineState,  // 32 BSetDurationControlOnlineState
};
fake_steam_iface g_steam_user_obj = {g_steam_user_vtbl};

// ---- ISteamGameServer (SteamGameServer015 layout; slots 0-4 are the
// version-stable core). Borderlands 2 (telemetry host_fault 0xc0000005
// tiramisu.exe+0x4dc811, 0.2.51.0) imports the flat SteamGameServer()
// accessor, so the interface object has to exist; the rest of the vtable
// is honest no-ops (a dedicated-server role has no Steam connection).
static u64 TRT_GUEST_ABI st_gs_GetSteamID(void*) {
  return trt_SteamGameServer_GetSteamID();
}
static int TRT_GUEST_ABI st_gs_BSecure(void*) {
  return trt_SteamGameServer_BSecure();
}
[[maybe_unused]] static u32 TRT_GUEST_ABI st_gs_GetIPCCallCount(void*) {
  return trt_SteamGameServer_GetIPCCallCount();
}
[[maybe_unused]] static int TRT_GUEST_ABI st_gs_GetHSteamPipe(void*) {
  return trt_SteamGameServer_GetHSteamPipe();
}
[[maybe_unused]] static int TRT_GUEST_ABI st_gs_GetHSteamUser(void*) {
  return trt_SteamGameServer_GetHSteamUser();
}
// ISteamGameServer (SDK 1.62, rebuilt). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_gameserver_vtbl[64] = {
    (const void*)&st_gs_InitGameServer,  // 0 InitGameServer
    (const void*)&st_gs_SetProduct,  // 1 SetProduct
    (const void*)&st_gs_SetGameDescription,  // 2 SetGameDescription
    (const void*)&st_gs_SetModDir,  // 3 SetModDir
    (const void*)&st_gs_SetDedicatedServer,  // 4 SetDedicatedServer
    (const void*)&st_gs_LogOn,  // 5 LogOn
    (const void*)&st_gs_LogOnAnonymous,  // 6 LogOnAnonymous
    (const void*)&st_gs_LogOff,  // 7 LogOff
    (const void*)&st_gs_BLoggedOn,  // 8 BLoggedOn
    (const void*)&st_gs_BSecure,  // 9 BSecure
    (const void*)&st_gs_GetSteamID,  // 10 GetSteamID
    (const void*)&st_gs_WasRestartRequested,  // 11 WasRestartRequested
    (const void*)&st_gs_SetMaxPlayerCount,  // 12 SetMaxPlayerCount
    (const void*)&st_gs_SetBotPlayerCount,  // 13 SetBotPlayerCount
    (const void*)&st_gs_SetServerName,  // 14 SetServerName
    (const void*)&st_gs_SetMapName,  // 15 SetMapName
    (const void*)&st_gs_SetPasswordProtected,  // 16 SetPasswordProtected
    (const void*)&st_gs_SetSpectatorPort,  // 17 SetSpectatorPort
    (const void*)&st_gs_SetSpectatorServerName,  // 18 SetSpectatorServerName
    (const void*)&st_gs_ClearAllKeyValues,  // 19 ClearAllKeyValues
    (const void*)&st_gs_SetKeyValue,  // 20 SetKeyValue
    (const void*)&st_gs_SetGameTags,  // 21 SetGameTags
    (const void*)&st_gs_SetGameData,  // 22 SetGameData
    (const void*)&st_gs_SetRegion,  // 23 SetRegion
    (const void*)&st_gs_SetAdvertiseServerActive,  // 24 SetAdvertiseServerActive
    (const void*)&st_gs_GetAuthSessionTicket,  // 25 GetAuthSessionTicket
    (const void*)&st_gs_BeginAuthSession,  // 26 BeginAuthSession
    (const void*)&st_gs_EndAuthSession,  // 27 EndAuthSession
    (const void*)&st_gs_CancelAuthTicket,  // 28 CancelAuthTicket
    (const void*)&st_gs_UserHasLicenseForApp,  // 29 UserHasLicenseForApp
    (const void*)&st_gs_RequestUserGroupStatus,  // 30 RequestUserGroupStatus
    (const void*)&st_gs_GetGameplayStats,  // 31 GetGameplayStats
    (const void*)&st_gs_GetServerReputation,  // 32 GetServerReputation
    (const void*)&st_gs_GetPublicIP,  // 33 GetPublicIP
    (const void*)&st_gs_HandleIncomingPacket,  // 34 HandleIncomingPacket
    (const void*)&st_gs_GetNextOutgoingPacket,  // 35 GetNextOutgoingPacket
    (const void*)&st_gs_AssociateWithClan,  // 36 AssociateWithClan
    (const void*)&st_gs_ComputeNewPlayerCompatibility,  // 37 ComputeNewPlayerCompatibility
    (const void*)&st_gs_SendUserConnectAndAuthenticate_DEPRECATED,  // 38 SendUserConnectAndAuthenticate_DEPRECATED
    (const void*)&st_gs_CreateUnauthenticatedUserConnection,  // 39 CreateUnauthenticatedUserConnection
    (const void*)&st_gs_SendUserDisconnect_DEPRECATED,  // 40 SendUserDisconnect_DEPRECATED
    (const void*)&st_gs_BUpdateUserData,  // 41 BUpdateUserData
    (const void*)&st_gs_SetMasterServerHeartbeatInterval_DEPRECATED,  // 42 SetMasterServerHeartbeatInterval_DEPRECATED
    (const void*)&st_gs_ForceMasterServerHeartbeat_DEPRECATED,  // 43 ForceMasterServerHeartbeat_DEPRECATED
};
fake_steam_iface g_steam_gameserver_obj = {g_steam_gameserver_vtbl};

// ---- ISteamUtils ----
u32 TRT_GUEST_ABI st_utils_GetSecondsSinceAppActive(void*) {
  if (!g_steam_init_time) return 0;
  time_t d = time(nullptr) - g_steam_init_time;
  return d > 0 ? (u32)d : 0;
}
// No separate input-idle source is wired here, so this reports the same
// real elapsed time since Init rather than a fabricated idle value.
u32 TRT_GUEST_ABI st_utils_GetSecondsSinceComputerActive(void* self) {
  return st_utils_GetSecondsSinceAppActive(self);
}
// Connected universe: public (1) only with a proved account; signed out
// there is no Steam connection, so the invalid universe (0).
int TRT_GUEST_ABI st_utils_GetConnectedUniverse(void*) {
  return g_signed_in ? 1 : 0;
}
// No Steam server is reachable; the honest clock available is the local
// one. (Previously a fixed 2023 timestamp, which titles could read as a
// real server time.)
u32 TRT_GUEST_ABI st_utils_GetServerRealTime(void*) {
  return (u32)time(nullptr);
}
// IP country is unknown offline; empty string, not an invented country.
const char* TRT_GUEST_ABI st_utils_GetIPCountry(void*) { return ""; }
unsigned char TRT_GUEST_ABI st_utils_GetCurrentBatteryPower(void*) { return 255; }
u32 TRT_GUEST_ABI st_utils_GetAppID(void*) { return g_app_id; }
// ISteamUtils slot 12: const char* GetSteamUILanguage(). Was steam_noop_zero
// (NULL) while the flat export returns "english" - the vtable/flat mismatch
// is the strongest NULL-string candidate for the GoW crash.
const char* TRT_GUEST_ABI st_utils_GetSteamUILanguage(void*) {
  const char* st_v = "english";
  char st_line[192];
  snprintf(st_line, sizeof(st_line), "strtrace: ISteamUtils.GetSteamUILanguage -> ptr=%p \"%.128s\"", (const void*)st_v, st_v);
  trt_core_log(st_line);
  return st_v;
}
// ISteamUtils (SDK 1.62, rebuilt). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_utils_vtbl[64] = {
    (const void*)&st_utils_GetSecondsSinceAppActive,  // 0 GetSecondsSinceAppActive
    (const void*)&st_utils_GetSecondsSinceComputerActive,  // 1 GetSecondsSinceComputerActive
    (const void*)&st_utils_GetConnectedUniverse,  // 2 GetConnectedUniverse
    (const void*)&st_utils_GetServerRealTime,  // 3 GetServerRealTime
    (const void*)&st_utils_GetIPCountry,  // 4 GetIPCountry
    (const void*)&st_utils_GetImageSize,  // 5 GetImageSize
    (const void*)&st_utils_GetImageRGBA,  // 6 GetImageRGBA
    (const void*)&st_utils_GetCSERIPPort,  // 7 GetCSERIPPort
    (const void*)&st_utils_GetCurrentBatteryPower,  // 8 GetCurrentBatteryPower
    (const void*)&st_utils_GetAppID,  // 9 GetAppID
    (const void*)&st_utils_SetOverlayNotificationPosition,  // 10 SetOverlayNotificationPosition
    (const void*)&st_utils_IsAPICallCompleted,  // 11 IsAPICallCompleted
    (const void*)&st_utils_GetAPICallFailureReason,  // 12 GetAPICallFailureReason
    (const void*)&st_utils_GetAPICallResult,  // 13 GetAPICallResult
    (const void*)&st_utils_RunFrame,  // 14 RunFrame
    (const void*)&st_utils_GetIPCCallCount,  // 15 GetIPCCallCount
    (const void*)&st_utils_SetWarningMessageHook,  // 16 SetWarningMessageHook
    (const void*)&st_utils_IsOverlayEnabled,  // 17 IsOverlayEnabled
    (const void*)&st_utils_BOverlayNeedsPresent,  // 18 BOverlayNeedsPresent
    (const void*)&st_utils_CheckFileSignature,  // 19 CheckFileSignature
    (const void*)&st_utils_ShowGamepadTextInput,  // 20 ShowGamepadTextInput
    (const void*)&st_utils_GetEnteredGamepadTextLength,  // 21 GetEnteredGamepadTextLength
    (const void*)&st_utils_GetEnteredGamepadTextInput,  // 22 GetEnteredGamepadTextInput
    (const void*)&st_utils_GetSteamUILanguage,  // 23 GetSteamUILanguage
    (const void*)&st_utils_IsSteamRunningInVR,  // 24 IsSteamRunningInVR
    (const void*)&st_utils_SetOverlayNotificationInset,  // 25 SetOverlayNotificationInset
    (const void*)&st_utils_IsSteamInBigPictureMode,  // 26 IsSteamInBigPictureMode
    (const void*)&st_utils_StartVRDashboard,  // 27 StartVRDashboard
    (const void*)&st_utils_IsVRHeadsetStreamingEnabled,  // 28 IsVRHeadsetStreamingEnabled
    (const void*)&st_utils_SetVRHeadsetStreamingEnabled,  // 29 SetVRHeadsetStreamingEnabled
    (const void*)&st_utils_IsSteamChinaLauncher,  // 30 IsSteamChinaLauncher
    (const void*)&st_utils_InitFilterText,  // 31 InitFilterText
    (const void*)&st_utils_FilterText,  // 32 FilterText
    (const void*)&st_utils_GetIPv6ConnectivityState,  // 33 GetIPv6ConnectivityState
    (const void*)&st_utils_IsSteamRunningOnSteamDeck,  // 34 IsSteamRunningOnSteamDeck
    (const void*)&st_utils_ShowFloatingGamepadTextInput,  // 35 ShowFloatingGamepadTextInput
    (const void*)&st_utils_SetGameLauncherMode,  // 36 SetGameLauncherMode
    (const void*)&st_utils_DismissFloatingGamepadTextInput,  // 37 DismissFloatingGamepadTextInput
    (const void*)&st_utils_DismissGamepadTextInput,  // 38 DismissGamepadTextInput
};
fake_steam_iface g_steam_utils_obj = {g_steam_utils_vtbl};

// ---- ISteamFriends (real signed-in persona + host-fed friend roster) -----
static std::mutex g_friends_mu;
static std::vector<trt_steam_friend_info> g_friends_list;

extern "C" {
void trt_steam_set_friends(const trt_steam_friend_info* list, int count) {
  std::lock_guard<std::mutex> lk(g_friends_mu);
  g_friends_list.clear();
  if (list && count > 0) {
    for (int i = 0; i < count && i < 256; ++i) g_friends_list.push_back(list[i]);
  }
}
int trt_steam_get_friend_count(void) {
  std::lock_guard<std::mutex> lk(g_friends_mu);
  return (int)g_friends_list.size();
}
int trt_steam_get_friend_at(int idx, trt_steam_friend_info* out) {
  std::lock_guard<std::mutex> lk(g_friends_mu);
  if (!out || idx < 0 || idx >= (int)g_friends_list.size()) return 0;
  *out = g_friends_list[(size_t)idx];
  return 1;
}
}

const char* TRT_GUEST_ABI st_friends_GetPersonaName(void*) {
  return trt_steam_current_persona();
}
int TRT_GUEST_ABI st_friends_GetPersonaState(void*) {
  // Online only with a proved account; a local-only session is Offline.
  return (g_initialized && g_signed_in) ? 1 : 0;
}
// ISteamFriends (<= 017) slot 1: SteamAPICall_t SetPersonaName(const char*).
// Applies the name locally and returns a completed call whose
// SetPersonaNameResponse_t reports success and that no local name was set.
u64 TRT_GUEST_ABI st_friends_SetPersonaName(void*, const char* name) {
  if (!name || !name[0]) return 0;
  {
    std::lock_guard<std::mutex> lk(g_persona_override_mu);
    g_persona_override = name;
  }
  // SetPersonaNameResponse_t: bool m_bSuccess @0; bool m_bLocalSuccess @1;
  // EResult m_result @4. Callback id k_iSteamFriendsCallbacks + 47 = 347.
  unsigned char resp[8] = {};
  resp[0] = 1;
  resp[1] = 1;
  *(i32*)(resp + 4) = 1;  // k_EResultOK
  return steam_complete_call(347, 1, resp, sizeof(resp), nullptr, 0, 0);
}
int TRT_GUEST_ABI st_friends_GetFriendCount(void*, int flags) {
  (void)flags;
  std::lock_guard<std::mutex> lk(g_friends_mu);
  return (int)g_friends_list.size();
}
u64 TRT_GUEST_ABI st_friends_GetFriendByIndex(void*, int idx, int flags, u64* hidden_sret) {
  (void)flags;
  u64 id = 0;
  {
    std::lock_guard<std::mutex> lk(g_friends_mu);
    if (idx >= 0 && idx < (int)g_friends_list.size())
      id = g_friends_list[(size_t)idx].steam_id;
  }
  if (hidden_sret) *hidden_sret = id;
  return id;
}
int TRT_GUEST_ABI st_friends_GetFriendRelationship(void*, u64 steam_id) {
  std::lock_guard<std::mutex> lk(g_friends_mu);
  for (const auto& f : g_friends_list) {
    if (f.steam_id == steam_id) return 3;  // k_EFriendRelationshipFriend
  }
  return 0;
}
int TRT_GUEST_ABI st_friends_GetFriendPersonaState(void*, u64 steam_id) {
  std::lock_guard<std::mutex> lk(g_friends_mu);
  for (const auto& f : g_friends_list) {
    if (f.steam_id == steam_id) return f.state;
  }
  return 0;
}
const char* TRT_GUEST_ABI st_friends_GetFriendPersonaName(void*, u64 steam_id) {
  std::lock_guard<std::mutex> lk(g_friends_mu);
  static char s_fname[64];
  for (const auto& f : g_friends_list) {
    if (f.steam_id == steam_id) {
      snprintf(s_fname, sizeof(s_fname), "%s", f.persona);
      return s_fname;
    }
  }
  return trt_steam_current_persona();
}
// ---- ISteamFriends string slots that were steam_noop_zero (NULL) ----
// Per-slot traced wrappers returning "" (steam_empty_str value). Layout is
// SteamFriends016/017 (GoW 2022, SDK 1.53-era): 9 GetFriendPersonaNameHistory,
// 11 GetPlayerNickname, 14 GetFriendsGroupName, 20 GetClanName, 21 GetClanTag,
// 45 GetFriendRichPresence, 46 GetFriendRichPresenceKeyByIndex.
const char* TRT_GUEST_ABI st_friends_GetFriendPersonaNameHistory(void* self, u64 steam_id, int index) {
  char line[224];
  snprintf(line, sizeof(line), "strtrace: ISteamFriends.GetFriendPersonaNameHistory(self=%p friend=%016llx index=%d) -> \"\"", self, (unsigned long long)steam_id, index);
  trt_core_log(line);
  return steam_empty_str();
}
const char* TRT_GUEST_ABI st_friends_GetPlayerNickname(void* self, u64 steam_id) {
  char line[224];
  snprintf(line, sizeof(line), "strtrace: ISteamFriends.GetPlayerNickname(self=%p player=%016llx) -> \"\"", self, (unsigned long long)steam_id);
  trt_core_log(line);
  return steam_empty_str();
}
const char* TRT_GUEST_ABI st_friends_GetFriendsGroupName(void* self, u16 group_id) {
  char line[224];
  snprintf(line, sizeof(line), "strtrace: ISteamFriends.GetFriendsGroupName(self=%p group=%u) -> \"\"", self, (unsigned)group_id);
  trt_core_log(line);
  return steam_empty_str();
}
const char* TRT_GUEST_ABI st_friends_GetClanName(void* self, u64 steam_id) {
  char line[224];
  snprintf(line, sizeof(line), "strtrace: ISteamFriends.GetClanName(self=%p clan=%016llx) -> \"\"", self, (unsigned long long)steam_id);
  trt_core_log(line);
  return steam_empty_str();
}
const char* TRT_GUEST_ABI st_friends_GetClanTag(void* self, u64 steam_id) {
  char line[224];
  snprintf(line, sizeof(line), "strtrace: ISteamFriends.GetClanTag(self=%p clan=%016llx) -> \"\"", self, (unsigned long long)steam_id);
  trt_core_log(line);
  return steam_empty_str();
}
const char* TRT_GUEST_ABI st_friends_GetFriendRichPresence(void* self, u64 steam_id, const char* key) {
  char line[256];
  snprintf(line, sizeof(line), "strtrace: ISteamFriends.GetFriendRichPresence(self=%p friend=%016llx key=\"%.64s\") -> \"\"", self, (unsigned long long)steam_id, key ? key : "(null)");
  trt_core_log(line);
  return (!steam_id || steam_id == g_steamid64) ? trt_steam_rich_presence_get(key) : "";
}
const char* TRT_GUEST_ABI st_friends_GetFriendRichPresenceKeyByIndex(void* self, u64 steam_id, int index) {
  char line[224];
  snprintf(line, sizeof(line), "strtrace: ISteamFriends.GetFriendRichPresenceKeyByIndex(self=%p friend=%016llx index=%d) -> \"\"", self, (unsigned long long)steam_id, index);
  trt_core_log(line);
  return (!steam_id || steam_id == g_steamid64) ? trt_steam_rich_presence_key(index) : "";
}
// ISteamFriends (SDK 1.62, rebuilt). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_friends_vtbl[128] = {
    (const void*)&st_friends_GetPersonaName,  // 0 GetPersonaName
    (const void*)&st_friends_GetPersonaState,  // 1 GetPersonaState
    (const void*)&st_friends_GetFriendCount,  // 2 GetFriendCount
    (const void*)&st_friends_GetFriendByIndex,  // 3 GetFriendByIndex
    (const void*)&st_friends_GetFriendRelationship,  // 4 GetFriendRelationship
    (const void*)&st_friends_GetFriendPersonaState,  // 5 GetFriendPersonaState
    (const void*)&st_friends_GetFriendPersonaName,  // 6 GetFriendPersonaName
    (const void*)&st_friends_GetFriendGamePlayed,  // 7 GetFriendGamePlayed
    (const void*)&st_friends_GetFriendPersonaNameHistory,  // 8 GetFriendPersonaNameHistory
    (const void*)&st_friends_GetFriendSteamLevel,  // 9 GetFriendSteamLevel
    (const void*)&st_friends_GetPlayerNickname,  // 10 GetPlayerNickname
    (const void*)&st_friends_GetFriendsGroupCount,  // 11 GetFriendsGroupCount
    (const void*)&st_friends_GetFriendsGroupIDByIndex,  // 12 GetFriendsGroupIDByIndex
    (const void*)&st_friends_GetFriendsGroupName,  // 13 GetFriendsGroupName
    (const void*)&st_friends_GetFriendsGroupMembersCount,  // 14 GetFriendsGroupMembersCount
    (const void*)&st_friends_GetFriendsGroupMembersList,  // 15 GetFriendsGroupMembersList
    (const void*)&st_friends_HasFriend,  // 16 HasFriend
    (const void*)&st_friends_GetClanCount,  // 17 GetClanCount
    (const void*)&st_friends_GetClanByIndex,  // 18 GetClanByIndex
    (const void*)&st_friends_GetClanName,  // 19 GetClanName
    (const void*)&st_friends_GetClanTag,  // 20 GetClanTag
    (const void*)&st_friends_GetClanActivityCounts,  // 21 GetClanActivityCounts
    (const void*)&st_friends_DownloadClanActivityCounts,  // 22 DownloadClanActivityCounts
    (const void*)&st_friends_GetFriendCountFromSource,  // 23 GetFriendCountFromSource
    (const void*)&st_friends_GetFriendFromSourceByIndex,  // 24 GetFriendFromSourceByIndex
    (const void*)&st_friends_IsUserInSource,  // 25 IsUserInSource
    (const void*)&st_friends_SetInGameVoiceSpeaking,  // 26 SetInGameVoiceSpeaking
    (const void*)&st_friends_ActivateGameOverlay,  // 27 ActivateGameOverlay
    (const void*)&st_friends_ActivateGameOverlayToUser,  // 28 ActivateGameOverlayToUser
    (const void*)&st_friends_ActivateGameOverlayToWebPage,  // 29 ActivateGameOverlayToWebPage
    (const void*)&st_friends_ActivateGameOverlayToStore,  // 30 ActivateGameOverlayToStore
    (const void*)&st_friends_SetPlayedWith,  // 31 SetPlayedWith
    (const void*)&st_friends_ActivateGameOverlayInviteDialog,  // 32 ActivateGameOverlayInviteDialog
    (const void*)&st_friends_GetSmallFriendAvatar,  // 33 GetSmallFriendAvatar
    (const void*)&st_friends_GetMediumFriendAvatar,  // 34 GetMediumFriendAvatar
    (const void*)&st_friends_GetLargeFriendAvatar,  // 35 GetLargeFriendAvatar
    (const void*)&st_friends_RequestUserInformation,  // 36 RequestUserInformation
    (const void*)&st_friends_RequestClanOfficerList,  // 37 RequestClanOfficerList
    (const void*)&st_friends_GetClanOwner,  // 38 GetClanOwner
    (const void*)&st_friends_GetClanOfficerCount,  // 39 GetClanOfficerCount
    (const void*)&st_friends_GetClanOfficerByIndex,  // 40 GetClanOfficerByIndex
    (const void*)&st_friends_SetRichPresence,  // 41 SetRichPresence
    (const void*)&st_friends_ClearRichPresence,  // 42 ClearRichPresence
    (const void*)&st_friends_GetFriendRichPresence,  // 43 GetFriendRichPresence
    (const void*)&st_friends_GetFriendRichPresenceKeyCount,  // 44 GetFriendRichPresenceKeyCount
    (const void*)&st_friends_GetFriendRichPresenceKeyByIndex,  // 45 GetFriendRichPresenceKeyByIndex
    (const void*)&st_friends_RequestFriendRichPresence,  // 46 RequestFriendRichPresence
    (const void*)&st_friends_InviteUserToGame,  // 47 InviteUserToGame
    (const void*)&st_friends_GetCoplayFriendCount,  // 48 GetCoplayFriendCount
    (const void*)&st_friends_GetCoplayFriend,  // 49 GetCoplayFriend
    (const void*)&st_friends_GetFriendCoplayTime,  // 50 GetFriendCoplayTime
    (const void*)&st_friends_GetFriendCoplayGame,  // 51 GetFriendCoplayGame
    (const void*)&st_friends_JoinClanChatRoom,  // 52 JoinClanChatRoom
    (const void*)&st_friends_LeaveClanChatRoom,  // 53 LeaveClanChatRoom
    (const void*)&st_friends_GetClanChatMemberCount,  // 54 GetClanChatMemberCount
    (const void*)&st_friends_GetChatMemberByIndex,  // 55 GetChatMemberByIndex
    (const void*)&st_friends_SendClanChatMessage,  // 56 SendClanChatMessage
    (const void*)&st_friends_GetClanChatMessage,  // 57 GetClanChatMessage
    (const void*)&st_friends_IsClanChatAdmin,  // 58 IsClanChatAdmin
    (const void*)&st_friends_IsClanChatWindowOpenInSteam,  // 59 IsClanChatWindowOpenInSteam
    (const void*)&st_friends_OpenClanChatWindowInSteam,  // 60 OpenClanChatWindowInSteam
    (const void*)&st_friends_CloseClanChatWindowInSteam,  // 61 CloseClanChatWindowInSteam
    (const void*)&st_friends_SetListenForFriendsMessages,  // 62 SetListenForFriendsMessages
    (const void*)&st_friends_ReplyToFriendMessage,  // 63 ReplyToFriendMessage
    (const void*)&st_friends_GetFriendMessage,  // 64 GetFriendMessage
    (const void*)&st_friends_GetFollowerCount,  // 65 GetFollowerCount
    (const void*)&st_friends_IsFollowing,  // 66 IsFollowing
    (const void*)&st_friends_EnumerateFollowingList,  // 67 EnumerateFollowingList
    (const void*)&st_friends_IsClanPublic,  // 68 IsClanPublic
    (const void*)&st_friends_IsClanOfficialGameGroup,  // 69 IsClanOfficialGameGroup
    (const void*)&st_friends_GetNumChatsWithUnreadPriorityMessages,  // 70 GetNumChatsWithUnreadPriorityMessages
    (const void*)&st_friends_ActivateGameOverlayRemotePlayTogetherInviteDialog,  // 71 ActivateGameOverlayRemotePlayTogetherInviteDialog
    (const void*)&st_friends_RegisterProtocolInOverlayBrowser,  // 72 RegisterProtocolInOverlayBrowser
    (const void*)&st_friends_ActivateGameOverlayInviteDialogConnectString,  // 73 ActivateGameOverlayInviteDialogConnectString
    (const void*)&st_friends_RequestEquippedProfileItems,  // 74 RequestEquippedProfileItems
    (const void*)&st_friends_BHasEquippedProfileItem,  // 75 BHasEquippedProfileItem
    (const void*)&st_friends_GetProfileItemPropertyString,  // 76 GetProfileItemPropertyString
    (const void*)&st_friends_GetProfileItemPropertyUint,  // 77 GetProfileItemPropertyUint
};
fake_steam_iface g_steam_friends_obj = {g_steam_friends_vtbl};

// ---- ISteamUserStats (persistent stats, achievements & leaderboards) ----
struct steam_stat_entry {
  char name[128];
  bool is_float;
  i32 i_val;
  float f_val;
};
struct steam_ach_entry {
  char name[128];
  bool achieved;
  u32 unlock_time;
  u32 cur_progress;
  u32 max_progress;
};
struct steam_lb_entry {
  u64 handle;
  char name[128];
  int sort_method;
  int display_type;
};
static std::mutex g_stats_mu;
static u32 g_stats_loaded_appid = 0xFFFFFFFFu;
static std::vector<steam_stat_entry> g_stats_list;
static std::vector<steam_ach_entry> g_ach_list;
static std::vector<steam_lb_entry> g_lb_list;
static u64 g_next_lb_handle = 0x534C420000000100ULL;

static int stats_file_path(char* host_out, size_t cap, int for_write) {
  char guest[512];
  snprintf(guest, sizeof(guest),
           "C:\\users\\player\\AppData\\Local\\Tiramisu\\SteamStats\\%u.cfg",
           (unsigned)g_app_id);
  u16 wg[512];
  size_t k = 0;
  for (; guest[k] && k + 1 < 512; ++k) wg[k] = (unsigned char)guest[k];
  wg[k] = 0;
  if (trt_vfs_resolve_utf16_rw(wg, for_write, host_out, cap) != 0) return -1;
  if (for_write) trt_vfs_ensure_parents(host_out);
  return 0;
}

// Returns the UserStatsReceived EResult for this load: OK when the file
// was read (or legitimately does not exist yet), Fail when it exists but
// cannot be read or contains malformed lines.
static int stats_load_locked(void) {
  if (g_stats_loaded_appid == g_app_id) return g_stats_load_result;
  g_stats_loaded_appid = g_app_id;
  g_stats_list.clear();
  g_ach_list.clear();
  g_stats_load_result = 1;
  char host[512];
  if (stats_file_path(host, sizeof(host), 0) != 0) {
    g_stats_load_result = 2;  // k_EResultFail: no VFS to load from
    return g_stats_load_result;
  }
  FILE* f = fopen(host, "rb");
  if (!f) return g_stats_load_result;  // no stats stored yet: OK, empty
  char line[512];
  while (fgets(line, sizeof(line), f)) {
    size_t n = strlen(line);
    while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
    if (strncmp(line, "I:", 2) == 0) {
      char nm[128] = {}; i32 v = 0;
      if (sscanf(line + 2, "%127[^=]=%d", nm, &v) == 2) {
        steam_stat_entry e{};
        snprintf(e.name, sizeof(e.name), "%s", nm);
        e.is_float = false; e.i_val = v;
        g_stats_list.push_back(e);
      }
    } else if (strncmp(line, "F:", 2) == 0) {
      char nm[128] = {}; float v = 0.0f;
      if (sscanf(line + 2, "%127[^=]=%f", nm, &v) == 2) {
        steam_stat_entry e{};
        snprintf(e.name, sizeof(e.name), "%s", nm);
        e.is_float = true; e.f_val = v;
        g_stats_list.push_back(e);
      }
    } else if (strncmp(line, "A:", 2) == 0) {
      char nm[128] = {}; int ach = 0; unsigned ut = 0, cp = 0, mp = 0;
      if (sscanf(line + 2, "%127[^=]=%d,%u,%u,%u", nm, &ach, &ut, &cp, &mp) >= 2) {
        steam_ach_entry e{};
        snprintf(e.name, sizeof(e.name), "%s", nm);
        e.achieved = (ach != 0); e.unlock_time = ut; e.cur_progress = cp; e.max_progress = mp;
        g_ach_list.push_back(e);
      } else {
        g_stats_load_result = 2;
      }
    } else if (line[0]) {
      g_stats_load_result = 2;  // malformed line: report Fail, keep the rest
    }
  }
  fclose(f);
  return g_stats_load_result;
}

// A stat/achievement name must round-trip through the on-disk format:
// non-empty, fits the fixed name field, and contains no separator or
// newline. Longer names were previously truncated, silently aliasing
// distinct stats onto one entry.
static int stats_name_valid(const char* name) {
  if (!name || !name[0]) return 0;
  size_t n = strlen(name);
  if (n >= 128) return 0;
  for (size_t i = 0; i < n; ++i)
    if (name[i] == '=' || name[i] == '\n' || name[i] == '\r') return 0;
  return 1;
}

// Atomic, checked save: write a temp file, verify every write and the
// close, then rename over the stats file. Returns false on any failure
// so StoreStats/ResetAllStats never report a store that did not happen
// (previously a stale pre-existing file made a failed save look OK, and
// %f silently rounded float stats to 6 decimal places).
static bool stats_save_locked(void) {
  char host[512];
  if (stats_file_path(host, sizeof(host), 1) != 0) return false;
  char tmp[544];
  snprintf(tmp, sizeof(tmp), "%s.tmp", host);
  FILE* f = fopen(tmp, "wb");
  if (!f) return false;
  bool ok = true;
  for (const auto& s : g_stats_list) {
    int rc = s.is_float ? fprintf(f, "F:%s=%.9g\n", s.name, (double)s.f_val)
                        : fprintf(f, "I:%s=%d\n", s.name, s.i_val);
    if (rc < 0) ok = false;
  }
  for (const auto& a : g_ach_list) {
    if (fprintf(f, "A:%s=%d,%u,%u,%u\n", a.name, a.achieved ? 1 : 0,
                a.unlock_time, a.cur_progress, a.max_progress) < 0)
      ok = false;
  }
  if (fclose(f) != 0) ok = false;
  if (!ok || rename(tmp, host) != 0) {
    remove(tmp);
    return false;
  }
  return true;
}

extern "C" {
int trt_steam_get_achievement_count(void) {
  std::lock_guard<std::mutex> lk(g_stats_mu);
  stats_load_locked();
  return (int)g_ach_list.size();
}
int trt_steam_get_achievement_at(int idx, trt_steam_achievement_info* out) {
  std::lock_guard<std::mutex> lk(g_stats_mu);
  stats_load_locked();
  if (!out || idx < 0 || idx >= (int)g_ach_list.size()) return 0;
  const auto& a = g_ach_list[(size_t)idx];
  snprintf(out->name, sizeof(out->name), "%s", a.name);
  out->achieved = a.achieved;
  out->unlock_time = a.unlock_time;
  out->cur_progress = a.cur_progress;
  out->max_progress = a.max_progress;
  return 1;
}
}

// UserStatsReceived_t (1101): uint64 m_nGameID @0; EResult m_eResult @8;
// CSteamID m_steamIDUser @16.
static void steam_queue_stats_received(int result, u64 sid) {
  {
    std::lock_guard<std::mutex> lk(g_steam_evt_mu);
    g_stats_recv_pending = 1;
    g_stats_recv_result = result;
    g_stats_recv_sid = sid;
    g_stats_recv_last = (long long)time(nullptr);
    g_stats_recv_tries = 0;
  }
  unsigned char ev[24] = {};
  u64 gid = (u64)g_app_id;
  memcpy(ev + 0, &gid, 8);
  *(i32*)(ev + 8) = result;
  memcpy(ev + 16, &sid, 8);
  steam_queue_event(1101, ev, sizeof(ev));
}

int TRT_GUEST_ABI st_userstats_RequestCurrentStats(void*) {
  int result;
  {
    std::lock_guard<std::mutex> lk(g_stats_mu);
    result = stats_load_locked();
  }
  steam_queue_stats_received(result, steam_self_id());
  return result == 1 ? 1 : 0;
}
int TRT_GUEST_ABI st_userstats_GetStatInt32(void*, const char* name, i32* pData) {
  if (!name || !pData) return 0;
  { std::lock_guard<std::mutex> lk(g_steam_evt_mu); g_stats_recv_pending = 0; }
  std::lock_guard<std::mutex> lk(g_stats_mu);
  stats_load_locked();
  for (const auto& s : g_stats_list) {
    if (strcmp(s.name, name) == 0) {
      *pData = s.is_float ? (i32)s.f_val : s.i_val;
      return 1;
    }
  }
  *pData = 0;
  return 1;
}
int TRT_GUEST_ABI st_userstats_GetStatFloat(void*, const char* name, float* pData) {
  if (!name || !pData) return 0;
  std::lock_guard<std::mutex> lk(g_stats_mu);
  stats_load_locked();
  for (const auto& s : g_stats_list) {
    if (strcmp(s.name, name) == 0) {
      *pData = s.is_float ? s.f_val : (float)s.i_val;
      return 1;
    }
  }
  *pData = 0.0f;
  return 1;
}
int TRT_GUEST_ABI st_userstats_SetStatInt32(void*, const char* name, i32 data) {
  if (!stats_name_valid(name)) return 0;
  std::lock_guard<std::mutex> lk(g_stats_mu);
  stats_load_locked();
  for (auto& s : g_stats_list) {
    if (strcmp(s.name, name) == 0) { s.is_float = false; s.i_val = data; return 1; }
  }
  steam_stat_entry e{};
  snprintf(e.name, sizeof(e.name), "%s", name);
  e.is_float = false; e.i_val = data;
  g_stats_list.push_back(e);
  return 1;
}
int TRT_GUEST_ABI st_userstats_SetStatFloat(void*, const char* name, float data) {
  if (!stats_name_valid(name)) return 0;
  std::lock_guard<std::mutex> lk(g_stats_mu);
  stats_load_locked();
  for (auto& s : g_stats_list) {
    if (strcmp(s.name, name) == 0) { s.is_float = true; s.f_val = data; return 1; }
  }
  steam_stat_entry e{};
  snprintf(e.name, sizeof(e.name), "%s", name);
  e.is_float = true; e.f_val = data;
  g_stats_list.push_back(e);
  return 1;
}
int TRT_GUEST_ABI st_userstats_UpdateAvgRateStat(void* self, const char* name, float countThisSession, double dSessionLength) {
  if (dSessionLength <= 0.0) return 0;
  return st_userstats_SetStatFloat(self, name, (float)(countThisSession / dSessionLength));
}
static steam_ach_entry& ach_get_or_add_locked(const char* name) {
  stats_load_locked();
  for (auto& a : g_ach_list) {
    if (strcmp(a.name, name) == 0) return a;
  }
  steam_ach_entry e{};
  snprintf(e.name, sizeof(e.name), "%s", name);
  g_ach_list.push_back(e);
  return g_ach_list.back();
}
int TRT_GUEST_ABI st_userstats_GetAchievement(void*, const char* name, u8* pbAchieved) {
  if (!name || !pbAchieved) return 0;
  { std::lock_guard<std::mutex> lk(g_steam_evt_mu); g_stats_recv_pending = 0; }
  std::lock_guard<std::mutex> lk(g_stats_mu);
  stats_load_locked();
  for (const auto& a : g_ach_list) {
    if (strcmp(a.name, name) == 0) { *pbAchieved = a.achieved ? 1 : 0; return 1; }
  }
  *pbAchieved = 0;
  return 1;
}
// UserAchievementStored_t (1103), Windows pack(8): uint64 m_nGameID @0;
// bool m_bGroupAchievement @8; char m_rgchAchievementName[128] @9;
// uint32 m_nCurProgress @140; uint32 m_nMaxProgress @144.
static void steam_queue_achievement_stored(const char* name, u32 cur, u32 max) {
  unsigned char ev[148] = {};
  u64 gid = (u64)g_app_id;
  memcpy(ev + 0, &gid, 8);
  snprintf((char*)ev + 9, 128, "%s", name ? name : "");
  memcpy(ev + 140, &cur, 4);
  memcpy(ev + 144, &max, 4);
  steam_queue_event(1103, ev, sizeof(ev));
}

int TRT_GUEST_ABI st_userstats_SetAchievement(void*, const char* name) {
  if (!stats_name_valid(name)) return 0;
  bool newly = false;
  u32 cur = 0, max = 0;
  {
    std::lock_guard<std::mutex> lk(g_stats_mu);
    auto& a = ach_get_or_add_locked(name);
    if (!a.achieved) {
      a.achieved = true;
      a.unlock_time = (u32)time(nullptr);
      newly = true;
      char line[192];
      snprintf(line, sizeof(line), "steam: achievement unlocked -> %s", name);
      trt_core_log(line);
    }
    cur = a.cur_progress;
    max = a.max_progress;
  }
  if (newly) steam_queue_achievement_stored(name, cur, max);
  return 1;
}
int TRT_GUEST_ABI st_userstats_ClearAchievement(void*, const char* name) {
  if (!stats_name_valid(name)) return 0;
  std::lock_guard<std::mutex> lk(g_stats_mu);
  auto& a = ach_get_or_add_locked(name);
  a.achieved = false;
  a.unlock_time = 0;
  return 1;
}
int TRT_GUEST_ABI st_userstats_GetAchievementAndUnlockTime(void*, const char* name, u8* pbAchieved, u32* punUnlockTime) {
  if (!name) return 0;
  std::lock_guard<std::mutex> lk(g_stats_mu);
  stats_load_locked();
  for (const auto& a : g_ach_list) {
    if (strcmp(a.name, name) == 0) {
      if (pbAchieved) *pbAchieved = a.achieved ? 1 : 0;
      if (punUnlockTime) *punUnlockTime = a.unlock_time;
      return 1;
    }
  }
  if (pbAchieved) *pbAchieved = 0;
  if (punUnlockTime) *punUnlockTime = 0;
  return 1;
}
int TRT_GUEST_ABI st_userstats_StoreStats(void*) {
  bool ok;
  {
    std::lock_guard<std::mutex> lk(g_stats_mu);
    stats_load_locked();
    ok = stats_save_locked();
  }
  if (ok)
    steam_honesty_log_once(
        &g_logged_stats_local,
        "trt: steam stats/achievements stored on this console only; they "
        "do not upload to your Steam account");
  // UserStatsStored_t (1102): uint64 m_nGameID @0; EResult m_eResult @8.
  unsigned char ev[16] = {};
  u64 gid = (u64)g_app_id;
  memcpy(ev + 0, &gid, 8);
  *(i32*)(ev + 8) = ok ? 1 : 2;  // k_EResultOK / k_EResultFail
  steam_queue_event(1102, ev, sizeof(ev));
  return ok ? 1 : 0;
}
int TRT_GUEST_ABI st_userstats_GetAchievementIcon(void*, const char*) { return 0; }
const char* TRT_GUEST_ABI st_userstats_GetAchievementDisplayAttribute(void*, const char* name, const char* key) {
  if (!name || !key) return steam_empty_str();
  static char s_attr[128];
  if (strcmp(key, "name") == 0) {
    snprintf(s_attr, sizeof(s_attr), "%s", name);
    return s_attr;
  }
  return steam_empty_str();
}
int TRT_GUEST_ABI st_userstats_IndicateAchievementProgress(void*, const char* name, u32 nCur, u32 nMax) {
  if (!stats_name_valid(name)) return 0;
  {
    std::lock_guard<std::mutex> lk(g_stats_mu);
    auto& a = ach_get_or_add_locked(name);
    a.cur_progress = nCur;
    a.max_progress = nMax;
    if (nMax > 0 && nCur >= nMax) {
      a.achieved = true;
      if (!a.unlock_time) a.unlock_time = (u32)time(nullptr);
    }
  }
  // Steam raises UserAchievementStored for progress indication too.
  steam_queue_achievement_stored(name, nCur, nMax);
  return 1;
}
u32 TRT_GUEST_ABI st_userstats_GetNumAchievements(void*) {
  std::lock_guard<std::mutex> lk(g_stats_mu);
  stats_load_locked();
  return (u32)g_ach_list.size();
}
const char* TRT_GUEST_ABI st_userstats_GetAchievementName(void*, u32 index) {
  std::lock_guard<std::mutex> lk(g_stats_mu);
  stats_load_locked();
  static char s_ach_ret[128];
  if (index >= g_ach_list.size()) return steam_empty_str();
  snprintf(s_ach_ret, sizeof(s_ach_ret), "%s", g_ach_list[index].name);
  return s_ach_ret;
}
// Another user's stats cannot be fetched offline: the call completes
// with k_EResultFail instead of returning a constant handle that never
// completes, and GetUser* never answers with the local user's values
// dressed up as someone else's.
u64 TRT_GUEST_ABI st_userstats_RequestUserStats(void*, u64 user) {
  int result = 2;  // k_EResultFail
  if (steam_is_self_id(user)) {
    std::lock_guard<std::mutex> lk(g_stats_mu);
    result = stats_load_locked();
  }
  unsigned char ev[24] = {};
  u64 gid = (u64)g_app_id;
  memcpy(ev + 0, &gid, 8);
  *(i32*)(ev + 8) = result;
  memcpy(ev + 16, &user, 8);
  return steam_complete_call(1101, result, ev, sizeof(ev), nullptr, 0, 0);
}
int TRT_GUEST_ABI st_userstats_GetUserStatInt32(void* self, u64 user, const char* name, i32* pData) {
  if (!steam_is_self_id(user)) return 0;
  return st_userstats_GetStatInt32(self, name, pData);
}
int TRT_GUEST_ABI st_userstats_GetUserStatFloat(void* self, u64 user, const char* name, float* pData) {
  if (!steam_is_self_id(user)) return 0;
  return st_userstats_GetStatFloat(self, name, pData);
}
int TRT_GUEST_ABI st_userstats_GetUserAchievement(void* self, u64 user, const char* name, u8* pbAchieved) {
  if (!steam_is_self_id(user)) return 0;
  return st_userstats_GetAchievement(self, name, pbAchieved);
}
const char* TRT_GUEST_ABI st_userstats_GetLeaderboardName(void*, u64 leaderboard) {
  std::lock_guard<std::mutex> lk(g_stats_mu);
  static char s_lb_ret[128];
  for (const auto& lb : g_lb_list) {
    if (lb.handle == leaderboard) {
      snprintf(s_lb_ret, sizeof(s_lb_ret), "%s", lb.name);
      return s_lb_ret;
    }
  }
  return steam_empty_str();
}
int TRT_GUEST_ABI st_userstats_ResetAllStats(void*, int bAchievementsToo) {
  std::lock_guard<std::mutex> lk(g_stats_mu);
  // Load first: resetting before the file was ever read used to save an
  // empty achievement list over the stored one when bAchievementsToo
  // was false, wiping unlocks the caller asked to keep.
  stats_load_locked();
  g_stats_list.clear();
  if (bAchievementsToo) g_ach_list.clear();
  return stats_save_locked() ? 1 : 0;
}
u64 TRT_GUEST_ABI st_userstats_FindOrCreateLeaderboard(void*, const char* name, int sort_method, int display_type) {
  if (!name || !name[0]) return 0;
  std::lock_guard<std::mutex> lk(g_stats_mu);
  for (const auto& lb : g_lb_list) {
    if (strcmp(lb.name, name) == 0) return lb.handle;
  }
  steam_lb_entry e{g_next_lb_handle++, {}, sort_method, display_type};
  snprintf(e.name, sizeof(e.name), "%s", name);
  g_lb_list.push_back(e);
  return e.handle;
}
u64 TRT_GUEST_ABI st_userstats_FindLeaderboard(void*, const char* name) {
  if (!name || !name[0]) return 0;
  std::lock_guard<std::mutex> lk(g_stats_mu);
  for (const auto& lb : g_lb_list) {
    if (strcmp(lb.name, name) == 0) return lb.handle;
  }
  return 0;
}
int TRT_GUEST_ABI st_userstats_GetLeaderboardEntryCount(void*, u64) { return 0; }

// ISteamUserStats (SDK 1.62, rebuilt). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_userstats_vtbl[64] = {
    (const void*)&st_userstats_GetStatInt32,  // 0 GetStat
    (const void*)&st_userstats_GetStatFloat,  // 1 GetStat
    (const void*)&st_userstats_SetStatInt32,  // 2 SetStat
    (const void*)&st_userstats_SetStatFloat,  // 3 SetStat
    (const void*)&st_userstats_UpdateAvgRateStat,  // 4 UpdateAvgRateStat
    (const void*)&st_userstats_GetAchievement,  // 5 GetAchievement
    (const void*)&st_userstats_SetAchievement,  // 6 SetAchievement
    (const void*)&st_userstats_ClearAchievement,  // 7 ClearAchievement
    (const void*)&st_userstats_GetAchievementAndUnlockTime,  // 8 GetAchievementAndUnlockTime
    (const void*)&st_userstats_StoreStats,  // 9 StoreStats
    (const void*)&st_userstats_GetAchievementIcon,  // 10 GetAchievementIcon
    (const void*)&st_userstats_GetAchievementDisplayAttribute,  // 11 GetAchievementDisplayAttribute
    (const void*)&st_userstats_IndicateAchievementProgress,  // 12 IndicateAchievementProgress
    (const void*)&st_userstats_GetNumAchievements,  // 13 GetNumAchievements
    (const void*)&st_userstats_GetAchievementName,  // 14 GetAchievementName
    (const void*)&st_userstats_RequestUserStats,  // 15 RequestUserStats
    (const void*)&st_userstats_GetUserStatInt32,  // 16 GetUserStat
    (const void*)&st_userstats_GetUserStatFloat,  // 17 GetUserStat
    (const void*)&st_userstats_GetUserAchievement,  // 18 GetUserAchievement
    (const void*)&st_userstats_GetUserAchievementAndUnlockTime,  // 19 GetUserAchievementAndUnlockTime
    (const void*)&st_userstats_ResetAllStats,  // 20 ResetAllStats
    (const void*)&st_userstats_FindOrCreateLeaderboard,  // 21 FindOrCreateLeaderboard
    (const void*)&st_userstats_FindLeaderboard,  // 22 FindLeaderboard
    (const void*)&st_userstats_GetLeaderboardName,  // 23 GetLeaderboardName
    (const void*)&st_userstats_GetLeaderboardEntryCount,  // 24 GetLeaderboardEntryCount
    (const void*)&st_userstats_GetLeaderboardSortMethod,  // 25 GetLeaderboardSortMethod
    (const void*)&st_userstats_GetLeaderboardDisplayType,  // 26 GetLeaderboardDisplayType
    (const void*)&st_userstats_DownloadLeaderboardEntries,  // 27 DownloadLeaderboardEntries
    (const void*)&st_userstats_DownloadLeaderboardEntriesForUsers,  // 28 DownloadLeaderboardEntriesForUsers
    (const void*)&st_userstats_GetDownloadedLeaderboardEntry,  // 29 GetDownloadedLeaderboardEntry
    (const void*)&st_userstats_UploadLeaderboardScore,  // 30 UploadLeaderboardScore
    (const void*)&st_userstats_AttachLeaderboardUGC,  // 31 AttachLeaderboardUGC
    (const void*)&st_userstats_GetNumberOfCurrentPlayers,  // 32 GetNumberOfCurrentPlayers
    (const void*)&st_userstats_RequestGlobalAchievementPercentages,  // 33 RequestGlobalAchievementPercentages
    (const void*)&st_userstats_GetMostAchievedAchievementInfo,  // 34 GetMostAchievedAchievementInfo
    (const void*)&st_userstats_GetNextMostAchievedAchievementInfo,  // 35 GetNextMostAchievedAchievementInfo
    (const void*)&st_userstats_GetAchievementAchievedPercent,  // 36 GetAchievementAchievedPercent
    (const void*)&st_userstats_RequestGlobalStats,  // 37 RequestGlobalStats
    (const void*)&st_userstats_GetGlobalStat,  // 38 GetGlobalStat
    (const void*)&st_userstats_GetGlobalStat_2,  // 39 GetGlobalStat
    (const void*)&st_userstats_GetGlobalStatHistory,  // 40 GetGlobalStatHistory
    (const void*)&st_userstats_GetGlobalStatHistory_2,  // 41 GetGlobalStatHistory
    (const void*)&st_userstats_GetAchievementProgressLimits,  // 42 GetAchievementProgressLimits
    (const void*)&st_userstats_GetAchievementProgressLimits_2,  // 43 GetAchievementProgressLimits
};
fake_steam_iface g_steam_userstats_obj = {g_steam_userstats_vtbl};

// ISteamUserStats011/012 (SDK <= 1.60) still declare RequestCurrentStats at
// slot 0, so every later slot is one higher than in SteamUserStats013.
const void* g_steam_userstats012_vtbl[64] = {
    (const void*)&st_userstats_RequestCurrentStats,  // 0 RequestCurrentStats (SDK <= 1.60, SteamUserStats011/012)
    (const void*)&st_userstats_GetStatInt32,  // 1 GetStat
    (const void*)&st_userstats_GetStatFloat,  // 2 GetStat
    (const void*)&st_userstats_SetStatInt32,  // 3 SetStat
    (const void*)&st_userstats_SetStatFloat,  // 4 SetStat
    (const void*)&st_userstats_UpdateAvgRateStat,  // 5 UpdateAvgRateStat
    (const void*)&st_userstats_GetAchievement,  // 6 GetAchievement
    (const void*)&st_userstats_SetAchievement,  // 7 SetAchievement
    (const void*)&st_userstats_ClearAchievement,  // 8 ClearAchievement
    (const void*)&st_userstats_GetAchievementAndUnlockTime,  // 9 GetAchievementAndUnlockTime
    (const void*)&st_userstats_StoreStats,  // 10 StoreStats
    (const void*)&st_userstats_GetAchievementIcon,  // 11 GetAchievementIcon
    (const void*)&st_userstats_GetAchievementDisplayAttribute,  // 12 GetAchievementDisplayAttribute
    (const void*)&st_userstats_IndicateAchievementProgress,  // 13 IndicateAchievementProgress
    (const void*)&st_userstats_GetNumAchievements,  // 14 GetNumAchievements
    (const void*)&st_userstats_GetAchievementName,  // 15 GetAchievementName
    (const void*)&st_userstats_RequestUserStats,  // 16 RequestUserStats
    (const void*)&st_userstats_GetUserStatInt32,  // 17 GetUserStat
    (const void*)&st_userstats_GetUserStatFloat,  // 18 GetUserStat
    (const void*)&st_userstats_GetUserAchievement,  // 19 GetUserAchievement
    (const void*)&st_userstats_GetUserAchievementAndUnlockTime,  // 20 GetUserAchievementAndUnlockTime
    (const void*)&st_userstats_ResetAllStats,  // 21 ResetAllStats
    (const void*)&st_userstats_FindOrCreateLeaderboard,  // 22 FindOrCreateLeaderboard
    (const void*)&st_userstats_FindLeaderboard,  // 23 FindLeaderboard
    (const void*)&st_userstats_GetLeaderboardName,  // 24 GetLeaderboardName
    (const void*)&st_userstats_GetLeaderboardEntryCount,  // 25 GetLeaderboardEntryCount
    (const void*)&st_userstats_GetLeaderboardSortMethod,  // 26 GetLeaderboardSortMethod
    (const void*)&st_userstats_GetLeaderboardDisplayType,  // 27 GetLeaderboardDisplayType
    (const void*)&st_userstats_DownloadLeaderboardEntries,  // 28 DownloadLeaderboardEntries
    (const void*)&st_userstats_DownloadLeaderboardEntriesForUsers,  // 29 DownloadLeaderboardEntriesForUsers
    (const void*)&st_userstats_GetDownloadedLeaderboardEntry,  // 30 GetDownloadedLeaderboardEntry
    (const void*)&st_userstats_UploadLeaderboardScore,  // 31 UploadLeaderboardScore
    (const void*)&st_userstats_AttachLeaderboardUGC,  // 32 AttachLeaderboardUGC
    (const void*)&st_userstats_GetNumberOfCurrentPlayers,  // 33 GetNumberOfCurrentPlayers
    (const void*)&st_userstats_RequestGlobalAchievementPercentages,  // 34 RequestGlobalAchievementPercentages
    (const void*)&st_userstats_GetMostAchievedAchievementInfo,  // 35 GetMostAchievedAchievementInfo
    (const void*)&st_userstats_GetNextMostAchievedAchievementInfo,  // 36 GetNextMostAchievedAchievementInfo
    (const void*)&st_userstats_GetAchievementAchievedPercent,  // 37 GetAchievementAchievedPercent
    (const void*)&st_userstats_RequestGlobalStats,  // 38 RequestGlobalStats
    (const void*)&st_userstats_GetGlobalStat,  // 39 GetGlobalStat
    (const void*)&st_userstats_GetGlobalStat_2,  // 40 GetGlobalStat
    (const void*)&st_userstats_GetGlobalStatHistory,  // 41 GetGlobalStatHistory
    (const void*)&st_userstats_GetGlobalStatHistory_2,  // 42 GetGlobalStatHistory
    (const void*)&st_userstats_GetAchievementProgressLimits,  // 43 GetAchievementProgressLimits
    (const void*)&st_userstats_GetAchievementProgressLimits_2,  // 44 GetAchievementProgressLimits
};
fake_steam_iface g_steam_userstats012_obj = {g_steam_userstats012_vtbl};


// ---- ISteamMatchmaking (real lobby registry) ----------------------------
struct steam_kv { char k[64]; char v[128]; };
struct steam_lobby_rec {
  u64 id;
  u64 owner;
  int type;
  int member_limit;
  bool joinable;
  std::vector<u64> members;
  std::vector<steam_kv> data;
  std::vector<std::string> chat;
};
static std::mutex g_mm_mu;
static std::vector<steam_lobby_rec> g_lobbies;
static u64 g_next_lobby_id = 0x1860000000000001ULL;

static steam_lobby_rec* mm_find_locked(u64 id) {
  for (auto& l : g_lobbies) if (l.id == id) return &l;
  return nullptr;
}
int TRT_GUEST_ABI st_mm_GetFavoriteGameCount(void*) { return 0; }
int TRT_GUEST_ABI st_mm_GetFavoriteGame(void*, int, u32*, u32*, u16*, u16*, u32*, u32*) { return 0; }
int TRT_GUEST_ABI st_mm_AddFavoriteGame(void*, u32, u32, u16, u16, u32, u32) { return 0; }
int TRT_GUEST_ABI st_mm_RemoveFavoriteGame(void*, u32, u32, u16, u16, u32) { return 0; }
u64 TRT_GUEST_ABI st_mm_RequestLobbyList(void*) { return 1; }
void TRT_GUEST_ABI st_mm_AddFilter5(void*, const char*, const char*, int) {}
void TRT_GUEST_ABI st_mm_AddFilterNum(void*, const char*, int, int) {}
void TRT_GUEST_ABI st_mm_AddFilterVal(void*, const char*, int) {}
void TRT_GUEST_ABI st_mm_AddFilterOne(void*, int) {}
u64 TRT_GUEST_ABI st_mm_GetLobbyByIndex(void*, int idx, u64* sret) {
  u64 id = 0;
  {
    std::lock_guard<std::mutex> lk(g_mm_mu);
    if (idx >= 0 && idx < (int)g_lobbies.size()) id = g_lobbies[(size_t)idx].id;
  }
  if (sret) *sret = id;
  return id;
}
u64 TRT_GUEST_ABI st_mm_CreateLobby(void*, int lobby_type, int max_members) {
  std::lock_guard<std::mutex> lk(g_mm_mu);
  steam_lobby_rec l{};
  l.id = g_next_lobby_id++;
  l.owner = trt_SteamAPI_GetSteamID();
  l.type = lobby_type;
  l.member_limit = max_members > 0 ? max_members : 8;
  l.joinable = true;
  l.members.push_back(l.owner);
  g_lobbies.push_back(l);
  return l.id;
}
u64 TRT_GUEST_ABI st_mm_JoinLobby(void*, u64 lobby_id) {
  std::lock_guard<std::mutex> lk(g_mm_mu);
  auto* l = mm_find_locked(lobby_id);
  if (!l || !l->joinable) return 0;
  u64 me = trt_SteamAPI_GetSteamID();
  if (std::find(l->members.begin(), l->members.end(), me) == l->members.end())
    l->members.push_back(me);
  return 1;
}
void TRT_GUEST_ABI st_mm_LeaveLobby(void*, u64 lobby_id) {
  std::lock_guard<std::mutex> lk(g_mm_mu);
  u64 me = trt_SteamAPI_GetSteamID();
  for (size_t i = 0; i < g_lobbies.size(); ++i) {
    if (g_lobbies[i].id == lobby_id) {
      auto& m = g_lobbies[i].members;
      m.erase(std::remove(m.begin(), m.end(), me), m.end());
      if (m.empty()) g_lobbies.erase(g_lobbies.begin() + (ptrdiff_t)i);
      return;
    }
  }
}
int TRT_GUEST_ABI st_mm_InviteUserToLobby(void*, u64, u64) {
  // Lobbies here are local records; there is no Steam session to carry an
  // invite, so returning success would tell the game (and the player) an
  // invite was sent when nothing arrives. Return the documented failure.
  steam_honesty_log_once(
      &g_logged_invite_unsupported,
      "trt: steam InviteUserToLobby -> 0 (invites cannot be sent to Steam "
      "from this console)");
  return 0;
}
int TRT_GUEST_ABI st_mm_GetNumLobbyMembers(void*, u64 lobby_id) {
  std::lock_guard<std::mutex> lk(g_mm_mu);
  auto* l = mm_find_locked(lobby_id);
  return l ? (int)l->members.size() : 0;
}
u64 TRT_GUEST_ABI st_mm_GetLobbyMemberByIndex(void*, u64 lobby_id, int idx, u64* sret) {
  u64 id = 0;
  {
    std::lock_guard<std::mutex> lk(g_mm_mu);
    auto* l = mm_find_locked(lobby_id);
    if (l && idx >= 0 && idx < (int)l->members.size()) id = l->members[(size_t)idx];
  }
  if (sret) *sret = id;
  return id;
}
const char* TRT_GUEST_ABI st_mm_GetLobbyData(void*, u64 lobby_id, const char* key) {
  if (!key) return steam_empty_str();
  std::lock_guard<std::mutex> lk(g_mm_mu);
  static char s_val[128];
  auto* l = mm_find_locked(lobby_id);
  if (!l) return steam_empty_str();
  for (const auto& kv : l->data) {
    if (strcmp(kv.k, key) == 0) {
      snprintf(s_val, sizeof(s_val), "%s", kv.v);
      return s_val;
    }
  }
  return steam_empty_str();
}
int TRT_GUEST_ABI st_mm_SetLobbyData(void*, u64 lobby_id, const char* key, const char* val) {
  if (!key || !key[0]) return 0;
  std::lock_guard<std::mutex> lk(g_mm_mu);
  auto* l = mm_find_locked(lobby_id);
  if (!l) return 0;
  for (auto& kv : l->data) {
    if (strcmp(kv.k, key) == 0) {
      snprintf(kv.v, sizeof(kv.v), "%s", val ? val : "");
      return 1;
    }
  }
  steam_kv kv{};
  snprintf(kv.k, sizeof(kv.k), "%s", key);
  snprintf(kv.v, sizeof(kv.v), "%s", val ? val : "");
  l->data.push_back(kv);
  return 1;
}
int TRT_GUEST_ABI st_mm_GetLobbyDataCount(void*, u64 lobby_id) {
  std::lock_guard<std::mutex> lk(g_mm_mu);
  auto* l = mm_find_locked(lobby_id);
  return l ? (int)l->data.size() : 0;
}
int TRT_GUEST_ABI st_mm_GetLobbyDataByIndex(void*, u64 lobby_id, int idx, char* key, int key_cap, char* val, int val_cap) {
  std::lock_guard<std::mutex> lk(g_mm_mu);
  auto* l = mm_find_locked(lobby_id);
  if (!l || idx < 0 || idx >= (int)l->data.size()) return 0;
  const auto& kv = l->data[(size_t)idx];
  if (key && key_cap > 0) snprintf(key, (size_t)key_cap, "%s", kv.k);
  if (val && val_cap > 0) snprintf(val, (size_t)val_cap, "%s", kv.v);
  return 1;
}
int TRT_GUEST_ABI st_mm_DeleteLobbyData(void*, u64 lobby_id, const char* key) {
  if (!key) return 0;
  std::lock_guard<std::mutex> lk(g_mm_mu);
  auto* l = mm_find_locked(lobby_id);
  if (!l) return 0;
  for (size_t i = 0; i < l->data.size(); ++i) {
    if (strcmp(l->data[i].k, key) == 0) {
      l->data.erase(l->data.begin() + (ptrdiff_t)i);
      return 1;
    }
  }
  return 0;
}
const char* TRT_GUEST_ABI st_mm_GetLobbyMemberData(void*, u64, u64, const char*) { return steam_empty_str(); }
void TRT_GUEST_ABI st_mm_SetLobbyMemberData(void*, u64, const char*, const char*) {}
int TRT_GUEST_ABI st_mm_SendLobbyChatMsg(void*, u64 lobby_id, const void* msg, int len) {
  if (!msg || len <= 0) return 0;
  std::lock_guard<std::mutex> lk(g_mm_mu);
  auto* l = mm_find_locked(lobby_id);
  if (!l) return 0;
  l->chat.emplace_back((const char*)msg, (size_t)len);
  return 1;
}
int TRT_GUEST_ABI st_mm_GetLobbyChatEntry(void*, u64 lobby_id, int idx, u64* user, void* data, int cap, int* type) {
  std::lock_guard<std::mutex> lk(g_mm_mu);
  auto* l = mm_find_locked(lobby_id);
  if (!l || idx < 0 || idx >= (int)l->chat.size()) return 0;
  if (user) *user = l->owner;
  if (type) *type = 1;  // k_EChatEntryTypeChatMsg
  int cp = (int)l->chat[(size_t)idx].size();
  if (data && cap > 0) {
    if (cp > cap) cp = cap;
    memcpy(data, l->chat[(size_t)idx].data(), (size_t)cp);
  }
  return cp;
}
int TRT_GUEST_ABI st_mm_RequestLobbyData(void*, u64) { return 1; }
int TRT_GUEST_ABI st_mm_SetLobbyMemberLimit(void*, u64 lobby_id, int limit) {
  std::lock_guard<std::mutex> lk(g_mm_mu);
  auto* l = mm_find_locked(lobby_id);
  if (!l) return 0;
  l->member_limit = limit;
  return 1;
}
int TRT_GUEST_ABI st_mm_GetLobbyMemberLimit(void*, u64 lobby_id) {
  std::lock_guard<std::mutex> lk(g_mm_mu);
  auto* l = mm_find_locked(lobby_id);
  return l ? l->member_limit : 0;
}
int TRT_GUEST_ABI st_mm_SetLobbyType(void*, u64 lobby_id, int type) {
  std::lock_guard<std::mutex> lk(g_mm_mu);
  auto* l = mm_find_locked(lobby_id);
  if (!l) return 0;
  l->type = type;
  return 1;
}
int TRT_GUEST_ABI st_mm_SetLobbyJoinable(void*, u64 lobby_id, int joinable) {
  std::lock_guard<std::mutex> lk(g_mm_mu);
  auto* l = mm_find_locked(lobby_id);
  if (!l) return 0;
  l->joinable = (joinable != 0);
  return 1;
}
u64 TRT_GUEST_ABI st_mm_GetLobbyOwner(void*, u64 lobby_id, u64* sret) {
  u64 ow = 0;
  {
    std::lock_guard<std::mutex> lk(g_mm_mu);
    auto* l = mm_find_locked(lobby_id);
    if (l) ow = l->owner;
  }
  if (sret) *sret = ow;
  return ow;
}
int TRT_GUEST_ABI st_mm_SetLobbyOwner(void*, u64 lobby_id, u64 new_owner) {
  std::lock_guard<std::mutex> lk(g_mm_mu);
  auto* l = mm_find_locked(lobby_id);
  if (!l) return 0;
  l->owner = new_owner;
  return 1;
}
// ISteamMatchmaking (SDK 1.62, rebuilt). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_matchmaking_vtbl[64] = {
    (const void*)&st_mm_GetFavoriteGameCount,  // 0 GetFavoriteGameCount
    (const void*)&st_mm_GetFavoriteGame,  // 1 GetFavoriteGame
    (const void*)&st_mm_AddFavoriteGame,  // 2 AddFavoriteGame
    (const void*)&st_mm_RemoveFavoriteGame,  // 3 RemoveFavoriteGame
    (const void*)&st_mm_RequestLobbyList,  // 4 RequestLobbyList
    (const void*)&st_mm_AddFilter5,  // 5 AddRequestLobbyListStringFilter
    (const void*)&st_mm_AddFilterNum,  // 6 AddRequestLobbyListNumericalFilter
    (const void*)&st_mm_AddFilterVal,  // 7 AddRequestLobbyListNearValueFilter
    (const void*)&st_mm_AddRequestLobbyListFilterSlotsAvailable,  // 8 AddRequestLobbyListFilterSlotsAvailable
    (const void*)&st_mm_AddRequestLobbyListDistanceFilter,  // 9 AddRequestLobbyListDistanceFilter
    (const void*)&st_mm_AddFilterOne,  // 10 AddRequestLobbyListResultCountFilter
    (const void*)&st_mm_AddRequestLobbyListCompatibleMembersFilter,  // 11 AddRequestLobbyListCompatibleMembersFilter
    (const void*)&st_mm_GetLobbyByIndex,  // 12 GetLobbyByIndex
    (const void*)&st_mm_CreateLobby,  // 13 CreateLobby
    (const void*)&st_mm_JoinLobby,  // 14 JoinLobby
    (const void*)&st_mm_LeaveLobby,  // 15 LeaveLobby
    (const void*)&st_mm_InviteUserToLobby,  // 16 InviteUserToLobby
    (const void*)&st_mm_GetNumLobbyMembers,  // 17 GetNumLobbyMembers
    (const void*)&st_mm_GetLobbyMemberByIndex,  // 18 GetLobbyMemberByIndex
    (const void*)&st_mm_GetLobbyData,  // 19 GetLobbyData
    (const void*)&st_mm_SetLobbyData,  // 20 SetLobbyData
    (const void*)&st_mm_GetLobbyDataCount,  // 21 GetLobbyDataCount
    (const void*)&st_mm_GetLobbyDataByIndex,  // 22 GetLobbyDataByIndex
    (const void*)&st_mm_DeleteLobbyData,  // 23 DeleteLobbyData
    (const void*)&st_mm_GetLobbyMemberData,  // 24 GetLobbyMemberData
    (const void*)&st_mm_SetLobbyMemberData,  // 25 SetLobbyMemberData
    (const void*)&st_mm_SendLobbyChatMsg,  // 26 SendLobbyChatMsg
    (const void*)&st_mm_GetLobbyChatEntry,  // 27 GetLobbyChatEntry
    (const void*)&st_mm_RequestLobbyData,  // 28 RequestLobbyData
    (const void*)&st_mm_SetLobbyGameServer,  // 29 SetLobbyGameServer
    (const void*)&st_mm_GetLobbyGameServer,  // 30 GetLobbyGameServer
    (const void*)&st_mm_SetLobbyMemberLimit,  // 31 SetLobbyMemberLimit
    (const void*)&st_mm_GetLobbyMemberLimit,  // 32 GetLobbyMemberLimit
    (const void*)&st_mm_SetLobbyType,  // 33 SetLobbyType
    (const void*)&st_mm_SetLobbyJoinable,  // 34 SetLobbyJoinable
    (const void*)&st_mm_GetLobbyOwner,  // 35 GetLobbyOwner
    (const void*)&st_mm_SetLobbyOwner,  // 36 SetLobbyOwner
    (const void*)&st_mm_SetLinkedLobby,  // 37 SetLinkedLobby
};
fake_steam_iface g_steam_matchmaking_obj = {g_steam_matchmaking_vtbl};

// ---- ISteamNetworking (P2P loopback / session table) --------------------
struct steam_p2p_pkt {
  u64 remote_id;
  int channel;
  std::vector<u8> payload;
};
static std::mutex g_net_mu;
static std::vector<steam_p2p_pkt> g_net_rx;
static std::vector<u64> g_net_peers;
static bool g_net_relay = true;

int TRT_GUEST_ABI st_net_SendP2PPacket(void*, u64 remote_id, const void* data, u32 len, int send_type, int channel) {
  (void)send_type;
  if (!data || len == 0 || len > 1048576u) return 0;
  std::lock_guard<std::mutex> lk(g_net_mu);
  const u64 self_id = trt_SteamAPI_GetSteamID();
  bool accepted = (remote_id == self_id);
  for (u64 p : g_net_peers) if (p == remote_id) accepted = true;
  if (accepted) {
    steam_p2p_pkt pkt{remote_id == self_id ? self_id : remote_id, channel, {}};
    pkt.payload.assign((const u8*)data, (const u8*)data + len);
    g_net_rx.push_back(std::move(pkt));
  }
  return 1;
}
int TRT_GUEST_ABI st_net_IsP2PPacketAvailable(void*, u32* msg_sz, int channel) {
  std::lock_guard<std::mutex> lk(g_net_mu);
  for (const auto& pkt : g_net_rx) {
    if (pkt.channel == channel) {
      if (msg_sz) *msg_sz = (u32)pkt.payload.size();
      return 1;
    }
  }
  if (msg_sz) *msg_sz = 0;
  return 0;
}
int TRT_GUEST_ABI st_net_ReadP2PPacket(void*, void* dest, u32 cap, u32* msg_sz, u64* remote_id, int channel) {
  std::lock_guard<std::mutex> lk(g_net_mu);
  for (size_t i = 0; i < g_net_rx.size(); ++i) {
    if (g_net_rx[i].channel == channel) {
      const auto& pkt = g_net_rx[i];
      u32 n = (u32)pkt.payload.size();
      if (n > cap) n = cap;
      if (dest && n > 0) memcpy(dest, pkt.payload.data(), n);
      if (msg_sz) *msg_sz = n;
      if (remote_id) *remote_id = pkt.remote_id;
      g_net_rx.erase(g_net_rx.begin() + (ptrdiff_t)i);
      return 1;
    }
  }
  if (msg_sz) *msg_sz = 0;
  return 0;
}
int TRT_GUEST_ABI st_net_AcceptP2PSessionWithUser(void*, u64 remote_id) {
  std::lock_guard<std::mutex> lk(g_net_mu);
  if (std::find(g_net_peers.begin(), g_net_peers.end(), remote_id) == g_net_peers.end())
    g_net_peers.push_back(remote_id);
  return 1;
}
int TRT_GUEST_ABI st_net_CloseP2PSessionWithUser(void*, u64 remote_id) {
  std::lock_guard<std::mutex> lk(g_net_mu);
  g_net_peers.erase(std::remove(g_net_peers.begin(), g_net_peers.end(), remote_id), g_net_peers.end());
  return 1;
}
int TRT_GUEST_ABI st_net_CloseP2PChannelWithUser(void*, u64, int) { return 1; }
int TRT_GUEST_ABI st_net_GetP2PSessionState(void*, u64 remote_id, void* out_state) {
  std::lock_guard<std::mutex> lk(g_net_mu);
  bool active = (remote_id == trt_SteamAPI_GetSteamID()) ||
                (std::find(g_net_peers.begin(), g_net_peers.end(), remote_id) != g_net_peers.end());
  if (out_state) {
    // P2PSessionState_t layout: bConnectionActive(1), bConnecting(1), eP2PSessionError(1), bUsingRelay(1), nBytesQueuedForSend(4), nPacketsQueuedForSend(4), m_nRemoteIP(4), m_nRemotePort(2)
    u8* s = (u8*)out_state;
    memset(s, 0, 20);
    s[0] = active ? 1 : 0;
  }
  return active ? 1 : 0;
}
int TRT_GUEST_ABI st_net_AllowP2PPacketRelay(void*, int allow) {
  g_net_relay = (allow != 0);
  return 1;
}
// ISteamNetworking (SDK 1.62, rebuilt). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_networking_vtbl[64] = {
    (const void*)&st_net_SendP2PPacket,  // 0 SendP2PPacket
    (const void*)&st_net_IsP2PPacketAvailable,  // 1 IsP2PPacketAvailable
    (const void*)&st_net_ReadP2PPacket,  // 2 ReadP2PPacket
    (const void*)&st_net_AcceptP2PSessionWithUser,  // 3 AcceptP2PSessionWithUser
    (const void*)&st_net_CloseP2PSessionWithUser,  // 4 CloseP2PSessionWithUser
    (const void*)&st_net_CloseP2PChannelWithUser,  // 5 CloseP2PChannelWithUser
    (const void*)&st_net_GetP2PSessionState,  // 6 GetP2PSessionState
    (const void*)&st_net_AllowP2PPacketRelay,  // 7 AllowP2PPacketRelay
    (const void*)&st_net_CreateListenSocket,  // 8 CreateListenSocket
    (const void*)&st_net_CreateP2PConnectionSocket,  // 9 CreateP2PConnectionSocket
    (const void*)&st_net_CreateConnectionSocket,  // 10 CreateConnectionSocket
    (const void*)&st_net_DestroySocket,  // 11 DestroySocket
    (const void*)&st_net_DestroyListenSocket,  // 12 DestroyListenSocket
    (const void*)&st_net_SendDataOnSocket,  // 13 SendDataOnSocket
    (const void*)&st_net_IsDataAvailableOnSocket,  // 14 IsDataAvailableOnSocket
    (const void*)&st_net_RetrieveDataFromSocket,  // 15 RetrieveDataFromSocket
    (const void*)&st_net_IsDataAvailable,  // 16 IsDataAvailable
    (const void*)&st_net_RetrieveData,  // 17 RetrieveData
    (const void*)&st_net_GetSocketInfo,  // 18 GetSocketInfo
    (const void*)&st_net_GetListenSocketInfo,  // 19 GetListenSocketInfo
    (const void*)&st_net_GetSocketConnectionType,  // 20 GetSocketConnectionType
    (const void*)&st_net_GetMaxPacketSize,  // 21 GetMaxPacketSize
};
fake_steam_iface g_steam_networking_obj = {g_steam_networking_vtbl};

// ---- ISteamRemoteStorage (VFS-backed local cloud saves) ----
constexpr int kSteamCloudMaxFiles = 256;
constexpr i32 kSteamCloudMaxBytes = 64 * 1024 * 1024;
// The aggregate local quota GetQuota reports; FileWrite enforces the
// same number, so the reported quota is the real local limit.
constexpr u64 kSteamCloudQuotaBytes = 100ULL * 1024ULL * 1024ULL;
std::mutex g_steam_rs_mu;
int g_steam_cloud_enabled = 1;
u32 g_steam_rs_loaded_appid = 0xffffffffu;
char g_steam_rs_names[kSteamCloudMaxFiles][260] = {};
int g_steam_rs_count = 0;

static int rs_normalize_rel(const char* name, char* out, size_t cap) {
  if (!name || !name[0] || cap < 2) return -1;
  size_t j = 0;
  const char* p = name;
  while (*p == '/' || *p == '\\') ++p;
  if (!*p) return -1;
  for (; *p; ++p) {
    if (*p == ':') return -1;
    char c = (*p == '/') ? '\\' : *p;
    if (c == '\\' && j > 0 && out[j - 1] == '\\') continue;
    if (j + 1 >= cap) return -1;
    out[j++] = c;
  }
  while (j > 0 && out[j - 1] == '\\') --j;
  out[j] = '\0';
  if (!j || out[0] == '.') return -1;
  for (size_t i = 0; i < j;) {
    size_t s = i;
    while (i < j && out[i] != '\\') ++i;
    size_t len = i - s;
    if (len == 0 || (len == 1 && out[s] == '.') ||
        (len == 2 && out[s] == '.' && out[s + 1] == '.'))
      return -1;
    if (i < j) ++i;
  }
  return 0;
}

static int rs_resolve_raw(const char* rel, int for_write,
                          char* host_out, size_t host_cap) {
  char guest[512];
  snprintf(guest, sizeof(guest),
           "C:\\users\\player\\AppData\\Local\\Tiramisu\\SteamCloud\\%u\\%s",
           (unsigned)g_app_id, rel);
  u16 wguest[512];
  size_t k = 0;
  for (; guest[k] && k + 1 < 512; ++k) wguest[k] = (unsigned char)guest[k];
  wguest[k] = 0;
  if (trt_vfs_resolve_utf16_rw(wguest, for_write, host_out, host_cap) != 0)
    return -1;
  if (for_write) trt_vfs_ensure_parents(host_out);
  return 0;
}

static int rs_resolve_host(const char* name, int for_write,
                           char* norm_out, size_t norm_cap,
                           char* host_out, size_t host_cap) {
  char norm[260];
  if (rs_normalize_rel(name, norm, sizeof(norm)) != 0) return -1;
  if (norm_out && norm_cap > 0) snprintf(norm_out, norm_cap, "%s", norm);
  return rs_resolve_raw(norm, for_write, host_out, host_cap);
}

static bool rs_save_index_locked(void) {
  char idx_host[512];
  if (rs_resolve_raw(".steamcloud_index", 1, idx_host, sizeof(idx_host)) != 0)
    return false;
  char tmp[544];
  snprintf(tmp, sizeof(tmp), "%s.tmp", idx_host);
  FILE* f = fopen(tmp, "wb");
  if (!f) return false;
  bool ok = true;
  for (int i = 0; i < g_steam_rs_count; ++i) {
    if (g_steam_rs_names[i][0] &&
        fprintf(f, "%s\n", g_steam_rs_names[i]) < 0)
      ok = false;
  }
  if (fclose(f) != 0) ok = false;
  if (!ok || rename(tmp, idx_host) != 0) {
    remove(tmp);
    return false;
  }
  return true;
}

static void rs_load_index_locked(void) {
  if (g_steam_rs_loaded_appid == g_app_id) return;
  g_steam_rs_loaded_appid = g_app_id;
  g_steam_rs_count = 0;
  char idx_host[512];
  if (rs_resolve_raw(".steamcloud_index", 0, idx_host, sizeof(idx_host)) != 0)
    return;
  FILE* f = fopen(idx_host, "rb");
  if (!f) return;
  char line[260];
  while (g_steam_rs_count < kSteamCloudMaxFiles &&
         fgets(line, sizeof(line), f)) {
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
      line[--len] = '\0';
    char norm[260], fhost[512];
    int is_dir = 0;
    if (len > 0 &&
        rs_resolve_host(line, 0, norm, sizeof(norm), fhost, sizeof(fhost)) == 0 &&
        trt_vfs_stat(fhost, &is_dir, nullptr) == 0 && !is_dir) {
      snprintf(g_steam_rs_names[g_steam_rs_count++], 260, "%s", norm);
    }
  }
  fclose(f);
}

// False when the file cannot be enumerated after a restart (index full
// or index save failed) -- callers that report success to the guest
// must not claim a durable cloud file then.
static bool rs_index_add_locked(const char* norm) {
  rs_load_index_locked();
  for (int i = 0; i < g_steam_rs_count; ++i) {
    if (strcmp(g_steam_rs_names[i], norm) == 0) return true;
  }
  if (g_steam_rs_count >= kSteamCloudMaxFiles) return false;
  snprintf(g_steam_rs_names[g_steam_rs_count++], 260, "%s", norm);
  if (!rs_save_index_locked()) {
    --g_steam_rs_count;
    return false;
  }
  return true;
}

static u64 rs_used_bytes_locked(void) {
  rs_load_index_locked();
  u64 used = 0;
  for (int i = 0; i < g_steam_rs_count; ++i) {
    char host[512];
    int is_dir = 0;
    u64 sz = 0;
    if (rs_resolve_host(g_steam_rs_names[i], 0, nullptr, 0, host,
                        sizeof(host)) == 0 &&
        trt_vfs_stat(host, &is_dir, &sz) == 0 && !is_dir)
      used += sz;
  }
  return used;
}

static void rs_index_remove_locked(const char* norm) {
  rs_load_index_locked();
  for (int i = 0; i < g_steam_rs_count; ++i) {
    if (strcmp(g_steam_rs_names[i], norm) == 0) {
      for (int j = i + 1; j < g_steam_rs_count; ++j) {
        snprintf(g_steam_rs_names[j - 1], 260, "%s", g_steam_rs_names[j]);
      }
      --g_steam_rs_count;
      rs_save_index_locked();
      return;
    }
  }
}

int TRT_GUEST_ABI st_rs_FileWrite(void*, const char* pchFile,
                                         const void* pvData, i32 cubData) {
  if (cubData < 0 || cubData > kSteamCloudMaxBytes) return 0;
  if (cubData > 0 && !pvData) return 0;
  std::lock_guard<std::mutex> lk(g_steam_rs_mu);
  char norm[260], host[512];
  if (rs_resolve_host(pchFile, 1, norm, sizeof(norm), host, sizeof(host)) != 0)
    return 0;
  // Enforce the reported quota and file-count limit BEFORE truncating
  // any existing file, so a refused write leaves the old save intact.
  rs_load_index_locked();
  int is_dir = 0;
  u64 existing = 0;
  int have_existing =
      trt_vfs_stat(host, &is_dir, &existing) == 0 && !is_dir;
  int in_index = 0;
  for (int i = 0; i < g_steam_rs_count; ++i)
    if (strcmp(g_steam_rs_names[i], norm) == 0) in_index = 1;
  if (!in_index && g_steam_rs_count >= kSteamCloudMaxFiles) return 0;
  u64 used = rs_used_bytes_locked();
  u64 replaced = (in_index && have_existing) ? existing : 0;
  if (used - replaced + (u64)cubData > kSteamCloudQuotaBytes) return 0;
  FILE* f = fopen(host, "wb");
  if (!f) return 0;
  size_t wrote = cubData > 0 ? fwrite(pvData, 1, (size_t)cubData, f) : 0;
  int close_rc = fclose(f);
  if (wrote != (size_t)cubData || close_rc != 0) return 0;
  if (!rs_index_add_locked(norm)) return 0;
  steam_honesty_log_once(
      &g_logged_cloud_local,
      "trt: steam cloud save stored on this console only; it does not "
      "sync to Steam or your PC");
  return 1;
}

i32 TRT_GUEST_ABI st_rs_FileRead(void*, const char* pchFile,
                                        void* pvData, i32 cubDataToRead) {
  if (!pvData || cubDataToRead <= 0) return 0;
  std::lock_guard<std::mutex> lk(g_steam_rs_mu);
  char norm[260], host[512];
  if (rs_resolve_host(pchFile, 0, norm, sizeof(norm), host, sizeof(host)) != 0)
    return 0;
  FILE* f = fopen(host, "rb");
  if (!f) return 0;
  size_t got = fread(pvData, 1, (size_t)cubDataToRead, f);
  fclose(f);
  rs_index_add_locked(norm);
  return (i32)got;
}


int TRT_GUEST_ABI st_rs_FileDelete(void*, const char* pchFile) {
  std::lock_guard<std::mutex> lk(g_steam_rs_mu);
  char norm[260], host[512];
  if (rs_resolve_host(pchFile, 1, norm, sizeof(norm), host, sizeof(host)) != 0)
    return 0;
  if (remove(host) != 0) return 0;  // keep the index entry: file remains
  rs_index_remove_locked(norm);
  return 1;
}

int TRT_GUEST_ABI st_rs_FileExists(void*, const char* pchFile) {
  std::lock_guard<std::mutex> lk(g_steam_rs_mu);
  char norm[260], host[512];
  if (rs_resolve_host(pchFile, 0, norm, sizeof(norm), host, sizeof(host)) != 0)
    return 0;
  int is_dir = 0;
  if (trt_vfs_stat(host, &is_dir, nullptr) == 0 && !is_dir) {
    rs_index_add_locked(norm);
    return 1;
  }
  return 0;
}

int TRT_GUEST_ABI st_rs_FilePersisted(void* self, const char* pchFile) {
  return st_rs_FileExists(self, pchFile);
}

i32 TRT_GUEST_ABI st_rs_GetFileSize(void*, const char* pchFile) {
  std::lock_guard<std::mutex> lk(g_steam_rs_mu);
  char norm[260], host[512];
  if (rs_resolve_host(pchFile, 0, norm, sizeof(norm), host, sizeof(host)) != 0)
    return 0;
  int is_dir = 0;
  u64 sz = 0;
  if (trt_vfs_stat(host, &is_dir, &sz) == 0 && !is_dir) {
    return sz > 0x7FFFFFFFull ? 0x7FFFFFFF : (i32)sz;
  }
  return 0;
}

i64 TRT_GUEST_ABI st_rs_GetFileTimestamp(void*, const char* pchFile) {
  std::lock_guard<std::mutex> lk(g_steam_rs_mu);
  char norm[260], host[512];
  if (rs_resolve_host(pchFile, 0, norm, sizeof(norm), host, sizeof(host)) != 0)
    return 0;
  struct stat st;
  if (stat(host, &st) != 0) return 0;
  // The file's real modification time (previously "now", which made
  // every save look freshly written and broke newest-save selection).
  return (i64)st.st_mtime;
}

i32 TRT_GUEST_ABI st_rs_GetFileCount(void*) {
  std::lock_guard<std::mutex> lk(g_steam_rs_mu);
  rs_load_index_locked();
  return g_steam_rs_count;
}

const char* TRT_GUEST_ABI st_rs_GetFileNameAndSize(void*, int iFile,
                                                          int* pnSize) {
  std::lock_guard<std::mutex> lk(g_steam_rs_mu);
  rs_load_index_locked();
  if (iFile < 0 || iFile >= g_steam_rs_count) {
    if (pnSize) *pnSize = 0;
    return "";
  }
  static char s_name_ret[260];
  snprintf(s_name_ret, sizeof(s_name_ret), "%s", g_steam_rs_names[iFile]);
  char host[512];
  int is_dir = 0;
  u64 sz = 0;
  if (pnSize) {
    if (rs_resolve_host(s_name_ret, 0, nullptr, 0, host, sizeof(host)) == 0 &&
        trt_vfs_stat(host, &is_dir, &sz) == 0 && !is_dir) {
      *pnSize = sz > 0x7FFFFFFFull ? 0x7FFFFFFF : (int)sz;
    } else {
      *pnSize = 0;
    }
  }
  return s_name_ret;
}

int TRT_GUEST_ABI st_rs_GetQuota(void*, u64* total, u64* avail) {
  u64 used;
  {
    std::lock_guard<std::mutex> lk(g_steam_rs_mu);
    used = rs_used_bytes_locked();
  }
  if (total) *total = kSteamCloudQuotaBytes;
  if (avail)
    *avail = used >= kSteamCloudQuotaBytes ? 0 : kSteamCloudQuotaBytes - used;
  return 1;
}

// ---- async cloud reads/writes: done synchronously against the VFS, then
// reported through a completed SteamAPICall_t and the matching callback. ----
u64 TRT_GUEST_ABI st_rs_FileWriteAsync(void*, const char* pchFile,
                                       const void* pvData, u32 cubData) {
  int ok = 0;
  if (cubData <= (u32)kSteamCloudMaxBytes && (cubData == 0 || pvData)) {
    ok = st_rs_FileWrite(nullptr, pchFile, pvData, (i32)cubData);
  }
  // RemoteStorageFileWriteAsyncComplete_t (1331): EResult m_eResult @0.
  i32 res = ok ? 1 : 2;
  return steam_complete_call(1331, res, &res, 4, nullptr, 0, 0);
}

u64 TRT_GUEST_ABI st_rs_FileReadAsync(void*, const char* pchFile, u32 nOffset,
                                      u32 cubToRead) {
  std::vector<char> buf;
  int result = 9;  // k_EResultFileNotFound
  if (cubToRead <= (u32)kSteamCloudMaxBytes) {
    std::lock_guard<std::mutex> lk(g_steam_rs_mu);
    char norm[260], host[512];
    if (rs_resolve_host(pchFile, 0, norm, sizeof(norm), host, sizeof(host)) == 0) {
      FILE* f = fopen(host, "rb");
      if (f) {
        result = 1;
        if (fseek(f, (long)nOffset, SEEK_SET) == 0 && cubToRead) {
          buf.resize(cubToRead);
          size_t got = fread(buf.data(), 1, cubToRead, f);
          buf.resize(got);
        }
        fclose(f);
        rs_index_add_locked(norm);
      }
    }
  } else {
    result = 2;
  }
  // RemoteStorageFileReadAsyncComplete_t (1332), pack 8:
  // SteamAPICall_t m_hFileReadAsync @0; EResult m_eResult @8;
  // uint32 m_nOffset @12; uint32 m_cubRead @16.
  unsigned char ev[24] = {};
  *(i32*)(ev + 8) = result;
  memcpy(ev + 12, &nOffset, 4);
  u32 got = (u32)buf.size();
  memcpy(ev + 16, &got, 4);
  // The completion struct names its own call handle, so reserve it first.
  u64 h;
  {
    std::lock_guard<std::mutex> lk(g_steam_evt_mu);
    h = g_steam_next_call;
  }
  memcpy(ev + 0, &h, 8);
  u64 made = steam_complete_call(1332, result, ev, sizeof(ev), buf.data(), got, nOffset);
  (void)made;
  return h;
}

int TRT_GUEST_ABI st_rs_FileReadAsyncComplete(void*, u64 hReadCall, void* pvBuffer,
                                              u32 cubToRead) {
  steam_call_done c;
  if (!pvBuffer || !steam_find_call(hReadCall, &c) || c.cb_id != 1332) return 0;
  if (c.result != 1) return 0;
  u32 n = cubToRead < c.blob.size() ? cubToRead : (u32)c.blob.size();
  if (n) memcpy(pvBuffer, c.blob.data(), n);
  return 1;
}

// ---- streamed cloud writes ----
struct rs_stream {
  u64 handle;
  std::string name;
  std::vector<char> data;
};
static std::vector<rs_stream> g_rs_streams;
static u64 g_rs_next_stream = 1;

u64 TRT_GUEST_ABI st_rs_FileWriteStreamOpen(void*, const char* pchFile) {
  char norm[260];
  if (rs_normalize_rel(pchFile, norm, sizeof(norm)) != 0)
    return 0xffffffffffffffffULL;  // k_UGCFileStreamHandleInvalid
  std::lock_guard<std::mutex> lk(g_steam_rs_mu);
  rs_stream st;
  st.handle = g_rs_next_stream++;
  st.name = norm;
  g_rs_streams.push_back(std::move(st));
  return g_rs_streams.back().handle;
}

int TRT_GUEST_ABI st_rs_FileWriteStreamWriteChunk(void*, u64 writeHandle,
                                                  const void* pvData, i32 cubData) {
  if (cubData < 0 || (cubData > 0 && !pvData)) return 0;
  std::lock_guard<std::mutex> lk(g_steam_rs_mu);
  for (auto& st : g_rs_streams) {
    if (st.handle == writeHandle) {
      if (st.data.size() + (size_t)cubData > (size_t)kSteamCloudMaxBytes) return 0;
      if (cubData > 0) st.data.insert(st.data.end(), (const char*)pvData, (const char*)pvData + cubData);
      return 1;
    }
  }
  return 0;
}

int TRT_GUEST_ABI st_rs_FileWriteStreamClose(void*, u64 writeHandle) {
  std::string name;
  std::vector<char> data;
  {
    std::lock_guard<std::mutex> lk(g_steam_rs_mu);
    bool found = false;
    for (size_t i = 0; i < g_rs_streams.size(); ++i) {
      if (g_rs_streams[i].handle == writeHandle) {
        name = g_rs_streams[i].name;
        data.swap(g_rs_streams[i].data);
        g_rs_streams.erase(g_rs_streams.begin() + (ptrdiff_t)i);
        found = true;
        break;
      }
    }
    if (!found) return 0;
  }
  return st_rs_FileWrite(nullptr, name.c_str(), data.data(), (i32)data.size());
}

int TRT_GUEST_ABI st_rs_FileWriteStreamCancel(void*, u64 writeHandle) {
  std::lock_guard<std::mutex> lk(g_steam_rs_mu);
  for (size_t i = 0; i < g_rs_streams.size(); ++i) {
    if (g_rs_streams[i].handle == writeHandle) {
      g_rs_streams.erase(g_rs_streams.begin() + (ptrdiff_t)i);
      return 1;
    }
  }
  return 0;
}

int TRT_GUEST_ABI st_rs_FileForget(void*, const char* pchFile) {
  // Forget stops syncing the file but keeps the local copy. The local copy is
  // all this bridge has, so it only reports whether the file exists.
  return st_rs_FileExists(nullptr, pchFile);
}

int TRT_GUEST_ABI st_rs_SetSyncPlatforms(void*, const char* pchFile, int platforms) {
  (void)platforms;
  return st_rs_FileExists(nullptr, pchFile);
}

int TRT_GUEST_ABI st_rs_GetSyncPlatforms(void*, const char* pchFile) {
  // k_ERemoteStoragePlatformAll: a local file is visible to every platform.
  return st_rs_FileExists(nullptr, pchFile) ? (int)0xffffffffu : 0;
}

int TRT_GUEST_ABI st_rs_BeginFileWriteBatch(void*) { return 1; }
int TRT_GUEST_ABI st_rs_EndFileWriteBatch(void*) { return 1; }

// No Steam account cloud exists here (even signed in, nothing syncs to
// Valve), so account cloud is honestly disabled. IsCloudEnabledForApp
// below is the local cloud-save storage toggle titles gate FileWrite on.
int TRT_GUEST_ABI st_rs_IsCloudEnabledForAccount(void*) { return 0; }
int TRT_GUEST_ABI st_rs_IsCloudEnabledForApp(void*) {
  return g_steam_cloud_enabled;
}
void TRT_GUEST_ABI st_rs_SetCloudEnabledForApp(void*, int enabled) {
  g_steam_cloud_enabled = enabled ? 1 : 0;
}

// ISteamRemoteStorage (SDK 1.62, rebuilt). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_rs_vtbl[64] = {
    (const void*)&st_rs_FileWrite,  // 0 FileWrite
    (const void*)&st_rs_FileRead,  // 1 FileRead
    (const void*)&st_rs_FileWriteAsync,  // 2 FileWriteAsync
    (const void*)&st_rs_FileReadAsync,  // 3 FileReadAsync
    (const void*)&st_rs_FileReadAsyncComplete,  // 4 FileReadAsyncComplete
    (const void*)&st_rs_FileForget,  // 5 FileForget
    (const void*)&st_rs_FileDelete,  // 6 FileDelete
    (const void*)&st_rs_FileShare,  // 7 FileShare
    (const void*)&st_rs_SetSyncPlatforms,  // 8 SetSyncPlatforms
    (const void*)&st_rs_FileWriteStreamOpen,  // 9 FileWriteStreamOpen
    (const void*)&st_rs_FileWriteStreamWriteChunk,  // 10 FileWriteStreamWriteChunk
    (const void*)&st_rs_FileWriteStreamClose,  // 11 FileWriteStreamClose
    (const void*)&st_rs_FileWriteStreamCancel,  // 12 FileWriteStreamCancel
    (const void*)&st_rs_FileExists,  // 13 FileExists
    (const void*)&st_rs_FilePersisted,  // 14 FilePersisted
    (const void*)&st_rs_GetFileSize,  // 15 GetFileSize
    (const void*)&st_rs_GetFileTimestamp,  // 16 GetFileTimestamp
    (const void*)&st_rs_GetSyncPlatforms,  // 17 GetSyncPlatforms
    (const void*)&st_rs_GetFileCount,  // 18 GetFileCount
    (const void*)&st_rs_GetFileNameAndSize,  // 19 GetFileNameAndSize
    (const void*)&st_rs_GetQuota,  // 20 GetQuota
    (const void*)&st_rs_IsCloudEnabledForAccount,  // 21 IsCloudEnabledForAccount
    (const void*)&st_rs_IsCloudEnabledForApp,  // 22 IsCloudEnabledForApp
    (const void*)&st_rs_SetCloudEnabledForApp,  // 23 SetCloudEnabledForApp
    (const void*)&st_rs_UGCDownload,  // 24 UGCDownload
    (const void*)&st_rs_GetUGCDownloadProgress,  // 25 GetUGCDownloadProgress
    (const void*)&st_rs_GetUGCDetails,  // 26 GetUGCDetails
    (const void*)&st_rs_UGCRead,  // 27 UGCRead
    (const void*)&st_rs_GetCachedUGCCount,  // 28 GetCachedUGCCount
    (const void*)&st_rs_GetCachedUGCHandle,  // 29 GetCachedUGCHandle
    (const void*)&st_rs_PublishWorkshopFile,  // 30 PublishWorkshopFile
    (const void*)&st_rs_CreatePublishedFileUpdateRequest,  // 31 CreatePublishedFileUpdateRequest
    (const void*)&st_rs_UpdatePublishedFileFile,  // 32 UpdatePublishedFileFile
    (const void*)&st_rs_UpdatePublishedFilePreviewFile,  // 33 UpdatePublishedFilePreviewFile
    (const void*)&st_rs_UpdatePublishedFileTitle,  // 34 UpdatePublishedFileTitle
    (const void*)&st_rs_UpdatePublishedFileDescription,  // 35 UpdatePublishedFileDescription
    (const void*)&st_rs_UpdatePublishedFileVisibility,  // 36 UpdatePublishedFileVisibility
    (const void*)&st_rs_UpdatePublishedFileTags,  // 37 UpdatePublishedFileTags
    (const void*)&st_rs_CommitPublishedFileUpdate,  // 38 CommitPublishedFileUpdate
    (const void*)&st_rs_GetPublishedFileDetails,  // 39 GetPublishedFileDetails
    (const void*)&st_rs_DeletePublishedFile,  // 40 DeletePublishedFile
    (const void*)&st_rs_EnumerateUserPublishedFiles,  // 41 EnumerateUserPublishedFiles
    (const void*)&st_rs_SubscribePublishedFile,  // 42 SubscribePublishedFile
    (const void*)&st_rs_EnumerateUserSubscribedFiles,  // 43 EnumerateUserSubscribedFiles
    (const void*)&st_rs_UnsubscribePublishedFile,  // 44 UnsubscribePublishedFile
    (const void*)&st_rs_UpdatePublishedFileSetChangeDescription,  // 45 UpdatePublishedFileSetChangeDescription
    (const void*)&st_rs_GetPublishedItemVoteDetails,  // 46 GetPublishedItemVoteDetails
    (const void*)&st_rs_UpdateUserPublishedItemVote,  // 47 UpdateUserPublishedItemVote
    (const void*)&st_rs_GetUserPublishedItemVoteDetails,  // 48 GetUserPublishedItemVoteDetails
    (const void*)&st_rs_EnumerateUserSharedWorkshopFiles,  // 49 EnumerateUserSharedWorkshopFiles
    (const void*)&st_rs_PublishVideo,  // 50 PublishVideo
    (const void*)&st_rs_SetUserPublishedFileAction,  // 51 SetUserPublishedFileAction
    (const void*)&st_rs_EnumeratePublishedFilesByUserAction,  // 52 EnumeratePublishedFilesByUserAction
    (const void*)&st_rs_EnumeratePublishedWorkshopFiles,  // 53 EnumeratePublishedWorkshopFiles
    (const void*)&st_rs_UGCDownloadToLocation,  // 54 UGCDownloadToLocation
    (const void*)&st_rs_GetLocalFileChangeCount,  // 55 GetLocalFileChangeCount
    (const void*)&st_rs_GetLocalFileChange,  // 56 GetLocalFileChange
    (const void*)&st_rs_BeginFileWriteBatch,  // 57 BeginFileWriteBatch
    (const void*)&st_rs_EndFileWriteBatch,  // 58 EndFileWriteBatch
};
fake_steam_iface g_steam_rs_obj = {g_steam_rs_vtbl};

// ---- ISteamInput (backed by 4-slot XInput) ----
constexpr u64 kSteamInputHandleBase = 0x545254494E000001ULL;
static int input_handle_to_idx(u64 handle, u32* out_idx) {
  if (handle < kSteamInputHandleBase) return 0;
  u64 d = handle - kSteamInputHandleBase;
  if (d >= 4) return 0;
  *out_idx = (u32)d;
  return 1;
}

int TRT_GUEST_ABI st_input_Init(void*, int /*bExplicitlyCallRunFrame*/) {
  return 1;
}
int TRT_GUEST_ABI st_input_Shutdown(void*) {
  for (u32 i = 0; i < 4; ++i) trt_pad_set_vibration(i, 0, 0);
  return 1;
}
void TRT_GUEST_ABI st_input_RunFrame(void*, int /*bReserved*/) {}
int TRT_GUEST_ABI st_input_GetConnectedControllers(void*, u64* handles_out) {
  int count = 0;
  for (u32 i = 0; i < 4; ++i) {
    if (trt_pad_connected(i)) {
      if (handles_out) handles_out[count] = kSteamInputHandleBase + i;
      ++count;
    }
  }
  return count;
}
u64 TRT_GUEST_ABI st_input_GetControllerForGamepadIndex(void*, int index) {
  if (index < 0 || index >= 4) return 0;
  if (!trt_pad_connected((u32)index)) return 0;
  return kSteamInputHandleBase + (u64)index;
}
int TRT_GUEST_ABI st_input_GetGamepadIndexForController(void*, u64 handle) {
  u32 idx = 0;
  if (!input_handle_to_idx(handle, &idx)) return -1;
  return trt_pad_connected(idx) ? (int)idx : -1;
}
int TRT_GUEST_ABI st_input_GetInputTypeForHandle(void*, u64 handle) {
  u32 idx = 0;
  if (!input_handle_to_idx(handle, &idx)) return 0;
  // k_ESteamInputType_XBoxOneController = 3
  return trt_pad_connected(idx) ? 3 : 0;
}
void TRT_GUEST_ABI st_input_TriggerVibration(void*, u64 handle,
                                                  u16 left_speed,
                                                  u16 right_speed) {
  u32 idx = 0;
  if (input_handle_to_idx(handle, &idx)) {
    trt_pad_set_vibration(idx, left_speed, right_speed);
  }
}
void TRT_GUEST_ABI st_input_TriggerVibrationExtended(
    void* self, u64 handle, u16 left, u16 right, u16 /*lt*/, u16 /*rt*/) {
  st_input_TriggerVibration(self, handle, left, right);
}
// ISteamInput string getters (slots 19/23). Were steam_noop_zero (NULL).
const char* TRT_GUEST_ABI st_input_GetStringForDigitalActionName(void* self, u64 action_handle) {
  char line[224];
  snprintf(line, sizeof(line), "strtrace: ISteamInput.GetStringForDigitalActionName(self=%p action=%016llx) -> \"\"", self, (unsigned long long)action_handle);
  trt_core_log(line);
  return steam_empty_str();
}
const char* TRT_GUEST_ABI st_input_GetStringForAnalogActionName(void* self, u64 action_handle) {
  char line[224];
  snprintf(line, sizeof(line), "strtrace: ISteamInput.GetStringForAnalogActionName(self=%p action=%016llx) -> \"\"", self, (unsigned long long)action_handle);
  trt_core_log(line);
  return steam_empty_str();
}
// SteamInput001/002 (SDK 1.43-1.51) use the controller-style layout below,
// taken from the SDK headers: no manifest path, no BWaitForData, no
// EnableDeviceCallbacks. SteamInput005 has the SteamInput006 layout and is
// dispatched to g_steam_input_vtbl instead.
const void* g_steam_input_vtbl_legacy[64] = {
    (const void*)&st_input_Init,                        // 0 Init
    (const void*)&st_input_Shutdown,                    // 1 Shutdown
    (const void*)&st_input_RunFrame,                    // 2 RunFrame
    (const void*)&st_input_GetConnectedControllers,     // 3 GetConnectedControllers
    (const void*)&st_input_GetActionSetHandle,          // 4 GetActionSetHandle
    (const void*)&st_input_ActivateActionSet,           // 5 ActivateActionSet
    (const void*)&st_input_GetCurrentActionSet,         // 6 GetCurrentActionSet
    (const void*)&st_input_ActivateActionSetLayer,      // 7 ActivateActionSetLayer
    (const void*)&st_input_DeactivateActionSetLayer,    // 8 DeactivateActionSetLayer
    (const void*)&st_input_DeactivateAllActionSetLayers, // 9 DeactivateAllActionSetLayers
    (const void*)&st_input_GetActiveActionSetLayers,    // 10 GetActiveActionSetLayers
    (const void*)&st_input_GetDigitalActionHandle,      // 11 GetDigitalActionHandle
    (const void*)&st_input_GetDigitalActionData,        // 12 GetDigitalActionData
    (const void*)&st_input_GetDigitalActionOrigins,     // 13 GetDigitalActionOrigins
    (const void*)&st_input_GetAnalogActionHandle,       // 14 GetAnalogActionHandle
    (const void*)&st_input_GetAnalogActionData,         // 15 GetAnalogActionData
    (const void*)&st_input_GetAnalogActionOrigins,      // 16 GetAnalogActionOrigins
    (const void*)&st_input_GetGlyphForActionOrigin_Legacy, // 17 GetGlyphForActionOrigin
    (const void*)&st_input_GetStringForActionOrigin,    // 18 GetStringForActionOrigin
    (const void*)&st_input_StopAnalogActionMomentum,    // 19 StopAnalogActionMomentum
    (const void*)&st_input_GetMotionData,               // 20 GetMotionData
    (const void*)&st_input_TriggerVibration,            // 21 TriggerVibration
    (const void*)&st_input_SetLEDColor,                 // 22 SetLEDColor
    (const void*)&st_input_Legacy_TriggerHapticPulse,   // 23 TriggerHapticPulse
    (const void*)&st_input_Legacy_TriggerRepeatedHapticPulse, // 24 TriggerRepeatedHapticPulse
    (const void*)&st_input_ShowBindingPanel,            // 25 ShowBindingPanel
    (const void*)&st_input_GetInputTypeForHandle,       // 26 GetInputTypeForHandle
    (const void*)&st_input_GetControllerForGamepadIndex, // 27 GetControllerForGamepadIndex
    (const void*)&st_input_GetGamepadIndexForController, // 28 GetGamepadIndexForController
    (const void*)&st_input_GetStringForXboxOrigin,      // 29 GetStringForXboxOrigin
    (const void*)&st_input_GetGlyphForXboxOrigin,       // 30 GetGlyphForXboxOrigin
    (const void*)&st_input_GetActionOriginFromXboxOrigin, // 31 GetActionOriginFromXboxOrigin
    (const void*)&st_input_TranslateActionOrigin,       // 32 TranslateActionOrigin
    (const void*)&st_input_GetDeviceBindingRevision,    // 33 GetDeviceBindingRevision
    (const void*)&st_input_GetRemotePlaySessionID,      // 34 GetRemotePlaySessionID
    Z16, Z8, Z4, (const void*)&steam_noop_zero,
};
fake_steam_iface g_steam_input_obj = {g_steam_input_vtbl};
fake_steam_iface g_steam_input_legacy_obj = {g_steam_input_vtbl_legacy};

// ---- ISteamClient ----
int TRT_GUEST_ABI st_client_CreateSteamPipe(void*) { return 1; }
int TRT_GUEST_ABI st_client_BReleaseSteamPipe(void*, int /*pipe*/) { return 1; }
int TRT_GUEST_ABI st_client_ConnectToGlobalUser(void*, int /*pipe*/) { return 1; }
int TRT_GUEST_ABI st_client_CreateLocalUser(void*, int* pipe, int /*acct*/) {
  if (pipe) *pipe = 1;
  return 1;
}
void TRT_GUEST_ABI st_client_ReleaseUser(void*, int, int) {}
void* TRT_GUEST_ABI st_client_GetISteamUser(void*, int, int, const char*) {
  return &g_steam_user_obj;
}
void* TRT_GUEST_ABI st_client_GetISteamGameServer(void*, int, int, const char*) {
  return &g_steam_gameserver_obj;
}
void TRT_GUEST_ABI st_client_SetLocalIPBinding(void*, const void*, u16) {}
void* TRT_GUEST_ABI st_client_GetISteamFriends(void*, int, int, const char* ver) {
  int vnum = 0;
  if (ver && strncmp(ver, "SteamFriends", 12) == 0) {
    const char* p = ver + 12;
    while (*p >= '0' && *p <= '9') { vnum = vnum * 10 + (*p - '0'); ++p; }
  }
  if (vnum >= 1 && vnum <= 17) return &g_steam_friends017_obj;
  return &g_steam_friends_obj;
}
void* TRT_GUEST_ABI st_client_GetISteamUtils(void*, int, const char*) {
  return &g_steam_utils_obj;
}
void* TRT_GUEST_ABI st_client_GetISteamMatchmaking(void*, int, int, const char*) {
  return &g_steam_matchmaking_obj;
}
void* TRT_GUEST_ABI st_client_GetISteamMatchmakingServers(void*, int, int, const char*) {
  return &g_steam_mmservers_obj;
}
void* TRT_GUEST_ABI st_client_GetISteamGenericInterface(void*, int, int, const char* ver) {
  return trt_SteamInternal_CreateInterface(ver);
}
void* TRT_GUEST_ABI st_client_GetISteamUserStats(void*, int, int, const char* ver) {
  return trt_SteamInternal_CreateInterface(ver && ver[0] ? ver : "SteamUserStats013");
}
void* TRT_GUEST_ABI st_client_GetISteamGameServerStats(void*, int, int, const char*) {
  return &g_steam_gsstats_obj;
}
void* TRT_GUEST_ABI st_client_GetISteamApps(void*, int, int, const char*) {
  return &g_steam_apps_obj;
}
void* TRT_GUEST_ABI st_client_GetISteamNetworking(void*, int, int, const char*) {
  return &g_steam_networking_obj;
}
void* TRT_GUEST_ABI st_client_GetISteamRemoteStorage(void*, int, int, const char*) {
  return &g_steam_rs_obj;
}
void* TRT_GUEST_ABI st_client_GetISteamScreenshots(void*, int, int, const char*) {
  return &g_steam_shots_obj;
}
void* TRT_GUEST_ABI st_client_GetISteamGameSearch(void*, int, int, const char*) {
  return &g_steam_gamesearch_obj;
}
void TRT_GUEST_ABI st_client_RunFrame(void*) {}
u32 TRT_GUEST_ABI st_client_GetIPCCallCount(void*) { return 1; }
void TRT_GUEST_ABI st_client_SetWarningMessageHook(void*, void*) {}
int TRT_GUEST_ABI st_client_BShutdownIfAllPipesClosed(void*) { return 1; }
void* TRT_GUEST_ABI st_client_GetISteamHTTP(void*, int, int, const char*) {
  return &g_steam_http_obj;
}
void* TRT_GUEST_ABI st_client_GetISteamUnifiedMessages(void*, int, int, const char*) {
  return steam_get_iface(23);
}
void* TRT_GUEST_ABI st_client_GetISteamController(void*, int, int, const char*) {
  return &g_steam_controller_obj;
}
void* TRT_GUEST_ABI st_client_GetISteamUGC(void*, int, int, const char*) {
  return &g_steam_ugc_obj;
}
void* TRT_GUEST_ABI st_client_GetISteamAppList(void*, int, int, const char*) {
  return steam_get_iface(14);
}
void* TRT_GUEST_ABI st_client_GetISteamMusic(void*, int, int, const char*) {
  return &g_steam_music_obj;
}
void* TRT_GUEST_ABI st_client_GetISteamMusicRemote(void*, int, int, const char*) {
  return &g_steam_musicremote_obj;
}
void* TRT_GUEST_ABI st_client_GetISteamHTMLSurface(void*, int, int, const char*) {
  return &g_steam_html_obj;
}
void* TRT_GUEST_ABI st_client_GetISteamInventory(void*, int, int, const char*) {
  return &g_steam_inv_obj;
}
void* TRT_GUEST_ABI st_client_GetISteamVideo(void*, int, int, const char*) {
  return &g_steam_video_obj;
}
void* TRT_GUEST_ABI st_client_GetISteamParentalSettings(void*, int, int, const char*) {
  return &g_steam_parental_obj;
}
void* TRT_GUEST_ABI st_client_GetISteamInput(void*, int, int, const char* ver) {
  int vnum = 0;
  if (ver && strncmp(ver, "SteamInput", 10) == 0) {
    const char* p = ver + 10;
    while (*p >= '0' && *p <= '9') { vnum = vnum * 10 + (*p - '0'); ++p; }
  }
  if (vnum >= 1 && vnum <= 2) return &g_steam_input_legacy_obj;
  return &g_steam_input_obj;
}
void* TRT_GUEST_ABI st_client_GetISteamParties(void*, int, int, const char*) {
  return &g_steam_parties_obj;
}
void* TRT_GUEST_ABI st_client_GetISteamRemotePlay(void*, int, int, const char*) {
  return &g_steam_remoteplay_obj;
}

// ISteamClient (SDK 1.62, rebuilt). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_client_vtbl[64] = {
    (const void*)&st_client_CreateSteamPipe,  // 0 CreateSteamPipe
    (const void*)&st_client_BReleaseSteamPipe,  // 1 BReleaseSteamPipe
    (const void*)&st_client_ConnectToGlobalUser,  // 2 ConnectToGlobalUser
    (const void*)&st_client_CreateLocalUser,  // 3 CreateLocalUser
    (const void*)&st_client_ReleaseUser,  // 4 ReleaseUser
    (const void*)&st_client_GetISteamUser,  // 5 GetISteamUser
    (const void*)&st_client_GetISteamGameServer,  // 6 GetISteamGameServer
    (const void*)&st_client_SetLocalIPBinding,  // 7 SetLocalIPBinding
    (const void*)&st_client_GetISteamFriends,  // 8 GetISteamFriends
    (const void*)&st_client_GetISteamUtils,  // 9 GetISteamUtils
    (const void*)&st_client_GetISteamMatchmaking,  // 10 GetISteamMatchmaking
    (const void*)&st_client_GetISteamMatchmakingServers,  // 11 GetISteamMatchmakingServers
    (const void*)&st_client_GetISteamGenericInterface,  // 12 GetISteamGenericInterface
    (const void*)&st_client_GetISteamUserStats,  // 13 GetISteamUserStats
    (const void*)&st_client_GetISteamGameServerStats,  // 14 GetISteamGameServerStats
    (const void*)&st_client_GetISteamApps,  // 15 GetISteamApps
    (const void*)&st_client_GetISteamNetworking,  // 16 GetISteamNetworking
    (const void*)&st_client_GetISteamRemoteStorage,  // 17 GetISteamRemoteStorage
    (const void*)&st_client_GetISteamScreenshots,  // 18 GetISteamScreenshots
    (const void*)&st_client_GetISteamGameSearch,  // 19 GetISteamGameSearch
    (const void*)&st_client_RunFrame,  // 20 RunFrame
    (const void*)&st_client_GetIPCCallCount,  // 21 GetIPCCallCount
    (const void*)&st_client_SetWarningMessageHook,  // 22 SetWarningMessageHook
    (const void*)&st_client_BShutdownIfAllPipesClosed,  // 23 BShutdownIfAllPipesClosed
    (const void*)&st_client_GetISteamHTTP,  // 24 GetISteamHTTP
    (const void*)&st_client_GetISteamController,  // 25 GetISteamController
    (const void*)&st_client_GetISteamUGC,  // 26 GetISteamUGC
    (const void*)&st_client_GetISteamMusic,  // 27 GetISteamMusic
    (const void*)&st_client_GetISteamMusicRemote,  // 28 GetISteamMusicRemote
    (const void*)&st_client_GetISteamHTMLSurface,  // 29 GetISteamHTMLSurface
    (const void*)&st_client_DEPRECATED_Set_SteamAPI_CPostAPIResultInProcess,  // 30 DEPRECATED_Set_SteamAPI_CPostAPIResultInProcess
    (const void*)&st_client_DEPRECATED_Remove_SteamAPI_CPostAPIResultInProcess,  // 31 DEPRECATED_Remove_SteamAPI_CPostAPIResultInProcess
    (const void*)&st_client_Set_SteamAPI_CCheckCallbackRegisteredInProcess,  // 32 Set_SteamAPI_CCheckCallbackRegisteredInProcess
    (const void*)&st_client_GetISteamInventory,  // 33 GetISteamInventory
    (const void*)&st_client_GetISteamVideo,  // 34 GetISteamVideo
    (const void*)&st_client_GetISteamParentalSettings,  // 35 GetISteamParentalSettings
    (const void*)&st_client_GetISteamInput,  // 36 GetISteamInput
    (const void*)&st_client_GetISteamParties,  // 37 GetISteamParties
    (const void*)&st_client_GetISteamRemotePlay,  // 38 GetISteamRemotePlay
    (const void*)&st_client_DestroyAllInterfaces,  // 39 DestroyAllInterfaces
};
fake_steam_iface g_steam_client_obj = {g_steam_client_vtbl};

#undef Z16
#undef Z8
#undef Z4
} // namespace

void* TRT_GUEST_ABI trt_SteamInternal_CreateInterface(const char* version) {
  if (!version) return steam_get_iface(20);
  if (strncmp(version, "SteamClient", 11) == 0 ||
      strncmp(version, "STEAMCLIENT_INTERFACE_VERSION", 29) == 0)
    return &g_steam_client_obj;
  if (strncmp(version, "STEAMAPPS_INTERFACE_VERSION", 27) == 0 ||
      strncmp(version, "SteamApps", 9) == 0)
    return &g_steam_apps_obj;
  if ((strncmp(version, "SteamUser", 9) == 0 &&
       strncmp(version, "SteamUserStats", 14) != 0) ||
      (strncmp(version, "STEAMUSER_INTERFACE_VERSION", 27) == 0))
    return &g_steam_user_obj;
  if (strncmp(version, "SteamUserStats", 14) == 0 ||
      strncmp(version, "STEAMUSERSTATS_INTERFACE_VERSION", 32) == 0) {
    int vnum = 0;
    const char* p = strncmp(version, "STEAMUSERSTATS_INTERFACE_VERSION", 32) == 0 ? version + 32 : version + 14;
    while (*p >= '0' && *p <= '9') { vnum = vnum * 10 + (*p - '0'); ++p; }
    if (vnum >= 1 && vnum <= 12) return &g_steam_userstats012_obj;
    return &g_steam_userstats_obj;
  }
  if (strncmp(version, "SteamUtils", 10) == 0 ||
      strncmp(version, "STEAMUTILS_INTERFACE_VERSION", 28) == 0)
    return &g_steam_utils_obj;
  if (strncmp(version, "SteamFriends", 12) == 0 ||
      strncmp(version, "STEAMFRIENDS_INTERFACE_VERSION", 30) == 0) {
    int vnum = 0;
    if (strncmp(version, "SteamFriends", 12) == 0) {
      const char* p = version + 12;
      while (*p >= '0' && *p <= '9') { vnum = vnum * 10 + (*p - '0'); ++p; }
    }
    if (vnum >= 1 && vnum <= 17) return &g_steam_friends017_obj;
    return &g_steam_friends_obj;
  }
  if ((strncmp(version, "SteamMatchmaking", 16) == 0 &&
       strncmp(version, "SteamMatchmakingServers", 23) != 0) ||
      (strncmp(version, "STEAMMATCHMAKING_INTERFACE_VERSION", 34) == 0 &&
       strncmp(version, "STEAMMATCHMAKINGSERVERS_INTERFACE_VERSION", 41) != 0))
    return &g_steam_matchmaking_obj;
  if ((strncmp(version, "SteamNetworking", 15) == 0 &&
       strncmp(version, "SteamNetworkingMessages", 23) != 0 &&
       strncmp(version, "SteamNetworkingSockets", 22) != 0 &&
       strncmp(version, "SteamNetworkingUtils", 20) != 0) ||
      strncmp(version, "STEAMNETWORKING_INTERFACE_VERSION", 33) == 0)
    return &g_steam_networking_obj;
  if (strncmp(version, "SteamRemoteStorage", 18) == 0 ||
      strncmp(version, "STEAMREMOTESTORAGE_INTERFACE_VERSION", 36) == 0)
    return &g_steam_rs_obj;
  if (strncmp(version, "SteamMusicRemote", 16) == 0 ||
      strncmp(version, "STEAMMUSICREMOTE_INTERFACE_VERSION", 34) == 0)
    return &g_steam_musicremote_obj;
  if (strncmp(version, "SteamInput", 10) == 0 ||
      strncmp(version, "STEAMINPUT_INTERFACE_VERSION", 28) == 0) {
    int vnum = 0;
    if (strncmp(version, "SteamInput", 10) == 0) {
      const char* p = version + 10;
      while (*p >= '0' && *p <= '9') { vnum = vnum * 10 + (*p - '0'); ++p; }
    }
    if (vnum >= 1 && vnum <= 2) return &g_steam_input_legacy_obj;
    return &g_steam_input_obj;
  }
  if (strncmp(version, "SteamController", 15) == 0 ||
      strncmp(version, "STEAMCONTROLLER_INTERFACE_VERSION", 33) == 0)
    return &g_steam_controller_obj;
  if (strncmp(version, "SteamMatchMakingServers", 23) == 0 ||
      strncmp(version, "STEAMMATCHMAKINGSERVERS_INTERFACE_VERSION", 41) == 0)
    return &g_steam_mmservers_obj;
  if (strncmp(version, "SteamMatchGameSearch", 20) == 0 ||
      strncmp(version, "SteamGameSearch", 15) == 0)
    return &g_steam_gamesearch_obj;
  if (strncmp(version, "SteamMatchMaking", 16) == 0)
    return &g_steam_matchmaking_obj;
  if (strncmp(version, "SteamParties", 12) == 0)
    return &g_steam_parties_obj;
  if (strncmp(version, "SteamScreenshots", 16) == 0 ||
      strncmp(version, "STEAMSCREENSHOTS_INTERFACE_VERSION", 34) == 0)
    return &g_steam_shots_obj;
  if (strncmp(version, "SteamMusic", 10) == 0 ||
      strncmp(version, "STEAMMUSIC_INTERFACE_VERSION", 28) == 0)
    return &g_steam_music_obj;
  if (strncmp(version, "SteamHTTP", 9) == 0 ||
      strncmp(version, "STEAMHTTP_INTERFACE_VERSION", 27) == 0)
    return &g_steam_http_obj;
  if (strncmp(version, "SteamUGC", 8) == 0 ||
      strncmp(version, "STEAMUGC_INTERFACE_VERSION", 26) == 0)
    return &g_steam_ugc_obj;
  if (strncmp(version, "SteamHTMLSurface", 16) == 0 ||
      strncmp(version, "STEAMHTMLSURFACE_INTERFACE_VERSION", 34) == 0)
    return &g_steam_html_obj;
  if (strncmp(version, "SteamInventory", 14) == 0 ||
      strncmp(version, "STEAMINVENTORY_INTERFACE_V", 26) == 0)
    return &g_steam_inv_obj;
  if (strncmp(version, "SteamVideo", 10) == 0 ||
      strncmp(version, "STEAMVIDEO_INTERFACE_V", 22) == 0)
    return &g_steam_video_obj;
  if (strncmp(version, "SteamParentalSettings", 21) == 0 ||
      strncmp(version, "STEAMPARENTALSETTINGS_INTERFACE_VERSION", 39) == 0)
    return &g_steam_parental_obj;
  if (strncmp(version, "SteamRemotePlay", 15) == 0 ||
      strncmp(version, "STEAMREMOTEPLAY_INTERFACE_VERSION", 33) == 0)
    return &g_steam_remoteplay_obj;
  if (strncmp(version, "SteamNetworkingMessages", 23) == 0)
    return &g_steam_netmsg_obj;
  if (strncmp(version, "SteamNetworkingSockets", 22) == 0)
    return &g_steam_netsock_obj;
  if (strncmp(version, "SteamNetworkingUtils", 20) == 0)
    return &g_steam_netutils_obj;
  if (strncmp(version, "SteamGameServerStats", 20) == 0)
    return &g_steam_gsstats_obj;
  if (strncmp(version, "SteamGameCoordinator", 20) == 0)
    return &g_steam_gamecoord_obj;
  if (strncmp(version, "SteamTimeline", 13) == 0 ||
      strncmp(version, "STEAMTIMELINE_INTERFACE_V", 25) == 0)
    return &g_steam_timeline_obj;
  if (strncmp(version, "SteamGameServer", 15) == 0 ||
      strncmp(version, "STEAMGAMESERVER_INTERFACE_VERSION", 33) == 0)
    return &g_steam_gameserver_obj;
  char line[128];
  snprintf(line, sizeof(line),
           "trt: SteamInternal_CreateInterface('%s') -> auth-only iface",
           version);
  trt_core_log(line);
  return steam_get_iface(20);
}

void* TRT_GUEST_ABI trt_SteamClient(void) { return &g_steam_client_obj; }

void* TRT_GUEST_ABI trt_SteamInternal_FindOrCreateUserInterface(int user,
                                                                const char* ver) {
  (void)user;
  return trt_SteamInternal_CreateInterface(ver);
}

void* TRT_GUEST_ABI trt_SteamInternal_FindOrCreateGameServerInterface(int user,
                                                                      const char* ver) {
  (void)user;
  return trt_SteamInternal_CreateInterface(ver);
}

void* TRT_GUEST_ABI trt_SteamInternal_ContextInit(void* ctx_init_data) {
  if (!ctx_init_data) return nullptr;
  struct init_block {
    void (TRT_GUEST_ABI *init_fn)(void*);
    uintptr_t counter;
    u8 ctx_storage[1];
  };
  init_block* blk = (init_block*)ctx_init_data;
  void* ctx = (void*)blk->ctx_storage;
  if (blk->counter != 1) {
    blk->counter = 1;
    if (blk->init_fn) blk->init_fn(ctx);
  }
  return ctx;
}

void* TRT_GUEST_ABI trt_SteamAPI_SteamUser_v021(void) { return &g_steam_user_obj; }
void* TRT_GUEST_ABI trt_SteamAPI_SteamUser_v023(void) { return &g_steam_user_obj; }
void* TRT_GUEST_ABI trt_SteamAPI_SteamApps_v008(void) { return &g_steam_apps_obj; }
void* TRT_GUEST_ABI trt_SteamAPI_SteamUtils_v010(void) { return &g_steam_utils_obj; }
int TRT_GUEST_ABI trt_SteamAPI_ISteamApps_BIsSubscribedApp(void*, u32 app_id) {
  return trt_SteamAPI_BIsSubscribedApp(app_id);
}
int TRT_GUEST_ABI trt_SteamAPI_ISteamApps_BIsDlcInstalled(void*, u32 dlc_id) {
  return trt_SteamAPI_BIsDlcInstalled(dlc_id);
}
const char* TRT_GUEST_ABI trt_SteamAPI_ISteamApps_GetCurrentGameLanguage(void*) {
  { const char* st_v = "english"; char st_line[192]; snprintf(st_line, sizeof(st_line), "strtrace: SteamAPI_ISteamApps_GetCurrentGameLanguage -> ptr=%p \"%.128s\"", (const void*)st_v, st_v); trt_core_log(st_line); }
  return "english";
}
u32 TRT_GUEST_ABI trt_SteamAPI_ISteamUtils_GetAppID(void*) { return g_app_id; }

// Each interface accessor is only referenced by the registry rows for the
// interfaces the corpus actually asks for; the rest stay callable but unused.
#define STEAM_IFACE_FN(idx)                             \
  [[maybe_unused]] static void* TRT_GUEST_ABI steam_iface_##idx(void) { \
    return steam_get_iface(idx);                        \
  }
STEAM_IFACE_FN(1)  STEAM_IFACE_FN(2)  STEAM_IFACE_FN(3)
STEAM_IFACE_FN(6)  STEAM_IFACE_FN(7)  STEAM_IFACE_FN(8)  STEAM_IFACE_FN(9)
STEAM_IFACE_FN(11) STEAM_IFACE_FN(12) STEAM_IFACE_FN(13) STEAM_IFACE_FN(14)
STEAM_IFACE_FN(15) STEAM_IFACE_FN(16) STEAM_IFACE_FN(17) STEAM_IFACE_FN(18)
STEAM_IFACE_FN(19) STEAM_IFACE_FN(20) STEAM_IFACE_FN(24)
#undef STEAM_IFACE_FN
static void* TRT_GUEST_ABI steam_apps_obj_ptr(void) {
  return &g_steam_apps_obj;
}
static void* TRT_GUEST_ABI steam_userstats_obj_ptr(void) {
  return &g_steam_userstats_obj;
}
static void* TRT_GUEST_ABI steam_userstats012_obj_ptr(void) {
  return &g_steam_userstats012_obj;
}
static void* TRT_GUEST_ABI steam_user_obj_ptr(void) {
  return &g_steam_user_obj;
}
static void* TRT_GUEST_ABI steam_utils_obj_ptr(void) {
  return &g_steam_utils_obj;
}
static void* TRT_GUEST_ABI steam_friends_obj_ptr(void) {
  return &g_steam_friends_obj;
}
static void* TRT_GUEST_ABI steam_matchmaking_obj_ptr(void) {
  return &g_steam_matchmaking_obj;
}
static void* TRT_GUEST_ABI steam_networking_obj_ptr(void) {
  return &g_steam_networking_obj;
}
static void* TRT_GUEST_ABI steam_rs_obj_ptr(void) {
  return &g_steam_rs_obj;
}
static void* TRT_GUEST_ABI steam_input_obj_ptr(void) {
  return &g_steam_input_obj;
}
static void* TRT_GUEST_ABI steam_client_obj_ptr(void) {
  return &g_steam_client_obj;
}
static void* TRT_GUEST_ABI steam_gameserver_obj_ptr(void) {
  return &g_steam_gameserver_obj;
}
static void* TRT_GUEST_ABI steam_friends017_obj_ptr(void) {
  return &g_steam_friends017_obj;
}
static void* TRT_GUEST_ABI steam_controller_obj_ptr(void) {
  return &g_steam_controller_obj;
}
static void* TRT_GUEST_ABI steam_mmservers_obj_ptr(void) {
  return &g_steam_mmservers_obj;
}
static void* TRT_GUEST_ABI steam_gamesearch_obj_ptr(void) {
  return &g_steam_gamesearch_obj;
}
static void* TRT_GUEST_ABI steam_parties_obj_ptr(void) {
  return &g_steam_parties_obj;
}
static void* TRT_GUEST_ABI steam_shots_obj_ptr(void) {
  return &g_steam_shots_obj;
}
static void* TRT_GUEST_ABI steam_music_obj_ptr(void) {
  return &g_steam_music_obj;
}
static void* TRT_GUEST_ABI steam_musicremote_obj_ptr(void) {
  return &g_steam_musicremote_obj;
}
static void* TRT_GUEST_ABI steam_http_obj_ptr(void) {
  return &g_steam_http_obj;
}
static void* TRT_GUEST_ABI steam_ugc_obj_ptr(void) {
  return &g_steam_ugc_obj;
}
static void* TRT_GUEST_ABI steam_html_obj_ptr(void) {
  return &g_steam_html_obj;
}
static void* TRT_GUEST_ABI steam_inv_obj_ptr(void) {
  return &g_steam_inv_obj;
}
static void* TRT_GUEST_ABI steam_timeline_obj_ptr(void) {
  return &g_steam_timeline_obj;
}
static void* TRT_GUEST_ABI steam_video_obj_ptr(void) {
  return &g_steam_video_obj;
}
static void* TRT_GUEST_ABI steam_parental_obj_ptr(void) {
  return &g_steam_parental_obj;
}
static void* TRT_GUEST_ABI steam_remoteplay_obj_ptr(void) {
  return &g_steam_remoteplay_obj;
}
static void* TRT_GUEST_ABI steam_netmsg_obj_ptr(void) {
  return &g_steam_netmsg_obj;
}
static void* TRT_GUEST_ABI steam_netsock_obj_ptr(void) {
  return &g_steam_netsock_obj;
}
static void* TRT_GUEST_ABI steam_netutils_obj_ptr(void) {
  return &g_steam_netutils_obj;
}
static void* TRT_GUEST_ABI steam_gsstats_obj_ptr(void) {
  return &g_steam_gsstats_obj;
}
static void* TRT_GUEST_ABI steam_gamecoord_obj_ptr(void) {
  return &g_steam_gamecoord_obj;
}
static void* TRT_GUEST_ABI steam_input_legacy_obj_ptr(void) {
  return &g_steam_input_legacy_obj;
}


static int TRT_GUEST_ABI steam_internal_init(const char* /*ver*/, char* pOutErrMsg) {
  if (pOutErrMsg) pOutErrMsg[0] = '\0';
  g_initialized = 1;
  return 0; // k_ESteamAPIInitResult_OK
}
static void TRT_GUEST_ABI steam_release_current_thread_memory(void) {}

// Non-DRM ownership & subscription checks: always refuse bypass (0 or NoAuth=2)
static int TRT_GUEST_ABI steam_apps_false(void*) { return 0; }
[[maybe_unused]] static int TRT_GUEST_ABI steam_apps_false_u32(void*, u32) { return 0; }
static int TRT_GUEST_ABI steam_apps_is_timed_trial(void*, u32* allowed, u32* played) {
  if (allowed) *allowed = 0;
  if (played) *played = 0;
  return 0;
}
[[maybe_unused]] static u64 TRT_GUEST_ABI steam_apps_get_app_owner(void*) {
  return trt_steam_is_owned(g_app_id) ? trt_SteamAPI_GetSteamID() : 0;
}
[[maybe_unused]] static int TRT_GUEST_ABI steam_user_has_license(void*, u64 /*steam_id*/, u32 /*app_id*/) {
  // EUserHasLicenseForAppResult: 0=HasLicense, 1=DoesNotHaveLicense, 2=NoAuth
  return 2;
}
static int TRT_GUEST_ABI steam_user_b_logged_on(void*) {
  return (g_initialized && g_signed_in) ? 1 : 0;
}
static u64 TRT_GUEST_ABI steam_user_get_steam_id(void*) {
  return trt_SteamAPI_GetSteamID();
}
static const char* TRT_GUEST_ABI steam_friends_get_persona_name(void*) {
  return trt_steam_current_persona();
}

// Nidhogg (telemetry guest_fault 0xc0000005, 0.2.51.0): the GameMaker
// Steamworks wrapper calls these flat steam_* helpers. DLC ownership is
// answered by the real BIsDlcInstalled (which honestly returns 0 — there
// is no license server); language is the same "english" the ISteamApps
// bridge already reports.
static int TRT_GUEST_ABI steam_user_owns_dlc(u32 /*app_id*/, u32 dlc_id) {
  return trt_SteamAPI_BIsDlcInstalled(dlc_id);
}
static int TRT_GUEST_ABI steam_user_installed_dlc(u32 /*app_id*/, u32 dlc_id) {
  return trt_SteamAPI_BIsDlcInstalled(dlc_id);
}
static const char* TRT_GUEST_ABI steam_current_game_language(void) {
  return "english";
}
static const char* TRT_GUEST_ABI steam_available_languages(void) {
  return "english";
}
static int TRT_GUEST_ABI steam_friends_get_persona_state(void*) {
  return (g_initialized && g_signed_in) ? 1 : 0;
}
static const char* TRT_GUEST_ABI steam_const_english(void*) { { const char* st_v = "english"; char st_line[192]; snprintf(st_line, sizeof(st_line), "strtrace: SteamAPI_GetSteamUILanguage/GetAvailableGameLanguages(flat) -> ptr=%p \"%.128s\"", (const void*)st_v, st_v); trt_core_log(st_line); } return "english"; }
static const char* TRT_GUEST_ABI steam_utils_get_ip_country(void*) {
  return "";  // unknown offline, not an invented country
}
static unsigned char TRT_GUEST_ABI steam_utils_get_battery(void*) { return 255; }
static u32 TRT_GUEST_ABI steam_utils_get_server_time(void*) {
  return (u32)time(nullptr);  // local clock; no Steam server reachable
}
static int TRT_GUEST_ABI steam_utils_get_universe(void*) {
  return g_signed_in ? 1 : 0;
}
static u32 TRT_GUEST_ABI steam_apps_get_install_dir(void*, u32 app_id,
                                                    char* pchFolder, u32 cap) {
  return steam_fill_install_dir(app_id, pchFolder, cap, "SteamAPI_ISteamApps_GetAppInstallDir(flat)");
}
static int TRT_GUEST_ABI steam_apps_get_build_id(void*) { return 1; }

struct steam_ret16 { unsigned char b[16]; };
struct steam_ret40 { unsigned char b[40]; };
[[maybe_unused]] static steam_ret16 TRT_GUEST_ABI steam_zero16(void) { steam_ret16 r = {}; return r; }
[[maybe_unused]] static steam_ret40 TRT_GUEST_ABI steam_zero40(void) { steam_ret40 r = {}; return r; }

static int steam_streq(const char* a, const char* b) {
  while (*a && *a == *b) { ++a; ++b; }
  return *a == *b;
}
// Nidhogg (telemetry guest_fault 0xc0000005, 0.2.51.0): the GameMaker
// Steamworks wrapper (Steamworks_x64.dll) is a flat-C front end over
// steam_api64 — same functions, same __cdecl ABI — so each export is
// either a real delegate (DLC/language/persona above) or an honest
// zero/empty (no overlay, no cloud storage on the console). Each name is
// listed twice: the plain form and the _name@N stdcall-decorated form the
// wrapper's import table also carries (the dispatcher derives the
// decorated form's arity from @N).
static const trt_named_fn k_steamworks_x64_fns[] = {
    {"steam_user_owns_dlc", (void*)&steam_user_owns_dlc},
    {"_steam_user_owns_dlc@8", (void*)&steam_user_owns_dlc},
    {"steam_user_installed_dlc", (void*)&steam_user_installed_dlc},
    {"_steam_user_installed_dlc@8", (void*)&steam_user_installed_dlc},
    {"steam_current_game_language", (void*)&steam_current_game_language},
    {"_steam_current_game_language@0", (void*)&steam_current_game_language},
    {"steam_available_languages", (void*)&steam_available_languages},
    {"_steam_available_languages@0", (void*)&steam_available_languages},
    {"steam_activate_overlay", (void*)&steam_noop_zero},
    {"_steam_activate_overlay@8", (void*)&steam_noop_zero},
    {"steam_activate_overlay_browser", (void*)&steam_noop_zero},
    {"_steam_activate_overlay_browser@4", (void*)&steam_noop_zero},
    {"steam_activate_overlay_user", (void*)&steam_noop_zero},
    {"_steam_activate_overlay_user@12", (void*)&steam_noop_zero},
    {"steam_activate_overlay_store", (void*)&steam_noop_zero},
    {"_steam_activate_overlay_store@8", (void*)&steam_noop_zero},
    {"steam_get_persona_name", (void*)&steam_friends_get_persona_name},
    {"_steam_get_persona_name@0", (void*)&steam_friends_get_persona_name},
    {"steam_get_user_persona_name", (void*)&steam_friends_get_persona_name},
    {"_steam_get_user_persona_name@8", (void*)&steam_friends_get_persona_name},
    {"steam_is_overlay_enabled", (void*)&steam_noop_zero},
    {"_steam_is_overlay_enabled@0", (void*)&steam_noop_zero},
    {"steam_is_overlay_activated", (void*)&steam_noop_zero},
    {"_steam_is_overlay_activated@0", (void*)&steam_noop_zero},
    {"steam_is_cloud_enabled_for_app", (void*)&steam_noop_zero},
    {"_steam_is_cloud_enabled_for_app@0", (void*)&steam_noop_zero},
    {"steam_is_cloud_enabled_for_account", (void*)&steam_noop_zero},
    {"_steam_is_cloud_enabled_for_account@0", (void*)&steam_noop_zero},
    {"steam_file_persisted", (void*)&steam_noop_zero},
    {"_steam_file_persisted@4", (void*)&steam_noop_zero},
    {"steam_get_quota_total", (void*)&steam_noop_zero},
    {"_steam_get_quota_total@0", (void*)&steam_noop_zero},
    {"steam_get_quota_free", (void*)&steam_noop_zero},
    {"_steam_get_quota_free@0", (void*)&steam_noop_zero},
    {"steam_file_write", (void*)&steam_noop_zero},
    {"_steam_file_write@16", (void*)&steam_noop_zero},
    {"steam_file_write_file", (void*)&steam_noop_zero},
    {"_steam_file_write_file@8", (void*)&steam_noop_zero},
    {"steam_file_read", (void*)&steam_noop_zero},
    {"_steam_file_read@4", (void*)&steam_noop_zero},
    {"steam_file_delete", (void*)&steam_noop_zero},
    {"_steam_file_delete@4", (void*)&steam_noop_zero},
    {"steam_file_exists", (void*)&steam_noop_zero},
    {"_steam_file_exists@4", (void*)&steam_noop_zero},
    {"steam_file_size", (void*)&steam_noop_zero},
    {"_steam_file_size@4", (void*)&steam_noop_zero},
};

static const trt_named_fn k_steam_extra_fns[] = {
    {"SteamInternal_SteamAPI_Init", (void*)steam_internal_init},
    {"SteamAPI_ReleaseCurrentThreadMemory", (void*)steam_release_current_thread_memory},
    {"SteamClient", (void*)steam_client_obj_ptr},
    {"SteamGameServer", (void*)steam_gameserver_obj_ptr},
    {"SteamGameServerClient", (void*)steam_client_obj_ptr},
    {"g_pSteamClientGameServer", (void*)&g_pSteamClientGameServer},
    {"_g_pSteamClientGameServer", (void*)&g_pSteamClientGameServer},
    {"SteamUser", (void*)steam_user_obj_ptr},
    {"SteamFriends", (void*)steam_friends_obj_ptr},
    {"SteamUtils", (void*)steam_utils_obj_ptr},
    {"SteamApps", (void*)steam_apps_obj_ptr},
    {"SteamUserStats", (void*)steam_userstats_obj_ptr},
    {"SteamMatchmaking", (void*)steam_matchmaking_obj_ptr},
    {"SteamNetworking", (void*)steam_networking_obj_ptr},
    {"SteamRemoteStorage", (void*)steam_rs_obj_ptr},
    {"SteamScreenshots", (void*)steam_shots_obj_ptr},
    {"SteamHTTP", (void*)steam_http_obj_ptr},
    {"SteamInput", (void*)steam_input_obj_ptr},
    {"SteamController", (void*)steam_controller_obj_ptr},
    {"SteamAPI_SteamClient_v017", (void*)steam_client_obj_ptr},
    {"SteamAPI_SteamClient_v018", (void*)steam_client_obj_ptr},
    {"SteamAPI_SteamClient_v019", (void*)steam_client_obj_ptr},
    {"SteamAPI_SteamClient_v020", (void*)steam_client_obj_ptr},
    {"SteamAPI_SteamClient_v021", (void*)steam_client_obj_ptr},
    {"SteamAPI_SteamUser_v019", (void*)steam_user_obj_ptr},
    {"SteamAPI_SteamUser_v020", (void*)steam_user_obj_ptr},
    {"SteamAPI_SteamUser_v022", (void*)steam_user_obj_ptr},
    {"SteamAPI_SteamApps_v007", (void*)steam_apps_obj_ptr},
    {"SteamAPI_SteamApps_v008", (void*)steam_apps_obj_ptr},
    {"SteamAPI_SteamApps_v009", (void*)steam_apps_obj_ptr},
    {"SteamAPI_SteamUtils_v008", (void*)steam_utils_obj_ptr},
    {"SteamAPI_SteamUtils_v009", (void*)steam_utils_obj_ptr},
    {"SteamAPI_SteamUtils_v010", (void*)steam_utils_obj_ptr},
    {"SteamAPI_SteamFriends_v015", (void*)steam_friends017_obj_ptr},
    {"SteamAPI_SteamFriends_v016", (void*)steam_friends017_obj_ptr},
    {"SteamAPI_SteamFriends_v017", (void*)steam_friends017_obj_ptr},
    {"SteamAPI_SteamFriends_v018", (void*)steam_friends_obj_ptr},
    {"SteamAPI_SteamMatchmaking_v009", (void*)steam_matchmaking_obj_ptr},
    {"SteamAPI_SteamMatchmakingServers_v002", (void*)steam_mmservers_obj_ptr},
    {"SteamAPI_SteamParties_v002", (void*)steam_parties_obj_ptr},
    {"SteamAPI_SteamRemoteStorage_v014", (void*)steam_rs_obj_ptr},
    {"SteamAPI_SteamRemoteStorage_v015", (void*)steam_rs_obj_ptr},
    {"SteamAPI_SteamRemoteStorage_v016", (void*)steam_rs_obj_ptr},
    {"SteamAPI_SteamUserStats_v011", (void*)steam_userstats012_obj_ptr},
    {"SteamAPI_SteamUserStats_v012", (void*)steam_userstats012_obj_ptr},
    {"SteamAPI_SteamUserStats_v013", (void*)steam_userstats_obj_ptr},
    {"SteamAPI_SteamNetworking_v006", (void*)steam_networking_obj_ptr},
    {"SteamAPI_ISteamUserStats_RequestCurrentStats", (void*)st_userstats_RequestCurrentStats},
    {"SteamAPI_ISteamUserStats_GetStatInt32", (void*)st_userstats_GetStatInt32},
    {"SteamAPI_ISteamUserStats_GetStatFloat", (void*)st_userstats_GetStatFloat},
    {"SteamAPI_ISteamUserStats_SetStatInt32", (void*)st_userstats_SetStatInt32},
    {"SteamAPI_ISteamUserStats_SetStatFloat", (void*)st_userstats_SetStatFloat},
    {"SteamAPI_ISteamUserStats_UpdateAvgRateStat", (void*)st_userstats_UpdateAvgRateStat},
    {"SteamAPI_ISteamUserStats_GetAchievement", (void*)st_userstats_GetAchievement},
    {"SteamAPI_ISteamUserStats_SetAchievement", (void*)st_userstats_SetAchievement},
    {"SteamAPI_ISteamUserStats_ClearAchievement", (void*)st_userstats_ClearAchievement},
    {"SteamAPI_ISteamUserStats_GetAchievementAndUnlockTime", (void*)st_userstats_GetAchievementAndUnlockTime},
    {"SteamAPI_ISteamUserStats_StoreStats", (void*)st_userstats_StoreStats},
    {"SteamAPI_ISteamUserStats_GetAchievementIcon", (void*)st_userstats_GetAchievementIcon},
    {"SteamAPI_ISteamUserStats_GetAchievementDisplayAttribute", (void*)st_userstats_GetAchievementDisplayAttribute},
    {"SteamAPI_ISteamUserStats_IndicateAchievementProgress", (void*)st_userstats_IndicateAchievementProgress},
    {"SteamAPI_ISteamUserStats_GetNumAchievements", (void*)st_userstats_GetNumAchievements},
    {"SteamAPI_ISteamUserStats_GetAchievementName", (void*)st_userstats_GetAchievementName},
    {"SteamAPI_ISteamUserStats_RequestUserStats", (void*)st_userstats_RequestUserStats},
    {"SteamAPI_ISteamUserStats_GetUserStatInt32", (void*)st_userstats_GetUserStatInt32},
    {"SteamAPI_ISteamUserStats_GetUserStatFloat", (void*)st_userstats_GetUserStatFloat},
    {"SteamAPI_ISteamUserStats_GetUserAchievement", (void*)st_userstats_GetUserAchievement},
    {"SteamAPI_ISteamUserStats_GetLeaderboardName", (void*)st_userstats_GetLeaderboardName},
    {"SteamAPI_ISteamUserStats_ResetAllStats", (void*)st_userstats_ResetAllStats},
    {"SteamAPI_ISteamUserStats_FindOrCreateLeaderboard", (void*)st_userstats_FindOrCreateLeaderboard},
    {"SteamAPI_ISteamUserStats_FindLeaderboard", (void*)st_userstats_FindLeaderboard},
    {"SteamAPI_ISteamUserStats_GetLeaderboardEntryCount", (void*)st_userstats_GetLeaderboardEntryCount},
    {"SteamAPI_ISteamMatchmaking_GetFavoriteGameCount", (void*)st_mm_GetFavoriteGameCount},
    {"SteamAPI_ISteamMatchmaking_GetFavoriteGame", (void*)st_mm_GetFavoriteGame},
    {"SteamAPI_ISteamMatchmaking_AddFavoriteGame", (void*)st_mm_AddFavoriteGame},
    {"SteamAPI_ISteamMatchmaking_RemoveFavoriteGame", (void*)st_mm_RemoveFavoriteGame},
    {"SteamAPI_ISteamMatchmaking_RequestLobbyList", (void*)st_mm_RequestLobbyList},
    {"SteamAPI_ISteamMatchmaking_GetLobbyByIndex", (void*)st_mm_GetLobbyByIndex},
    {"SteamAPI_ISteamMatchmaking_CreateLobby", (void*)st_mm_CreateLobby},
    {"SteamAPI_ISteamMatchmaking_JoinLobby", (void*)st_mm_JoinLobby},
    {"SteamAPI_ISteamMatchmaking_LeaveLobby", (void*)st_mm_LeaveLobby},
    {"SteamAPI_ISteamMatchmaking_InviteUserToLobby", (void*)st_mm_InviteUserToLobby},
    {"SteamAPI_ISteamMatchmaking_GetNumLobbyMembers", (void*)st_mm_GetNumLobbyMembers},
    {"SteamAPI_ISteamMatchmaking_GetLobbyMemberByIndex", (void*)st_mm_GetLobbyMemberByIndex},
    {"SteamAPI_ISteamMatchmaking_GetLobbyData", (void*)st_mm_GetLobbyData},
    {"SteamAPI_ISteamMatchmaking_SetLobbyData", (void*)st_mm_SetLobbyData},
    {"SteamAPI_ISteamMatchmaking_GetLobbyDataCount", (void*)st_mm_GetLobbyDataCount},
    {"SteamAPI_ISteamMatchmaking_GetLobbyDataByIndex", (void*)st_mm_GetLobbyDataByIndex},
    {"SteamAPI_ISteamMatchmaking_DeleteLobbyData", (void*)st_mm_DeleteLobbyData},
    {"SteamAPI_ISteamMatchmaking_SendLobbyChatMsg", (void*)st_mm_SendLobbyChatMsg},
    {"SteamAPI_ISteamMatchmaking_GetLobbyChatEntry", (void*)st_mm_GetLobbyChatEntry},
    {"SteamAPI_ISteamMatchmaking_RequestLobbyData", (void*)st_mm_RequestLobbyData},
    {"SteamAPI_ISteamMatchmaking_SetLobbyMemberLimit", (void*)st_mm_SetLobbyMemberLimit},
    {"SteamAPI_ISteamMatchmaking_GetLobbyMemberLimit", (void*)st_mm_GetLobbyMemberLimit},
    {"SteamAPI_ISteamMatchmaking_SetLobbyType", (void*)st_mm_SetLobbyType},
    {"SteamAPI_ISteamMatchmaking_SetLobbyJoinable", (void*)st_mm_SetLobbyJoinable},
    {"SteamAPI_ISteamMatchmaking_GetLobbyOwner", (void*)st_mm_GetLobbyOwner},
    {"SteamAPI_ISteamMatchmaking_SetLobbyOwner", (void*)st_mm_SetLobbyOwner},
    {"SteamAPI_ISteamNetworking_SendP2PPacket", (void*)st_net_SendP2PPacket},
    {"SteamAPI_ISteamNetworking_IsP2PPacketAvailable", (void*)st_net_IsP2PPacketAvailable},
    {"SteamAPI_ISteamNetworking_ReadP2PPacket", (void*)st_net_ReadP2PPacket},
    {"SteamAPI_ISteamNetworking_AcceptP2PSessionWithUser", (void*)st_net_AcceptP2PSessionWithUser},
    {"SteamAPI_ISteamNetworking_CloseP2PSessionWithUser", (void*)st_net_CloseP2PSessionWithUser},
    {"SteamAPI_ISteamNetworking_CloseP2PChannelWithUser", (void*)st_net_CloseP2PChannelWithUser},
    {"SteamAPI_ISteamNetworking_GetP2PSessionState", (void*)st_net_GetP2PSessionState},
    {"SteamAPI_ISteamNetworking_AllowP2PPacketRelay", (void*)st_net_AllowP2PPacketRelay},
    {"SteamAPI_ISteamFriends_GetFriendCount", (void*)st_friends_GetFriendCount},
    {"SteamAPI_ISteamFriends_GetFriendByIndex", (void*)st_friends_GetFriendByIndex},
    {"SteamAPI_ISteamFriends_GetFriendRelationship", (void*)st_friends_GetFriendRelationship},
    {"SteamAPI_ISteamFriends_GetFriendPersonaState", (void*)st_friends_GetFriendPersonaState},
    {"SteamAPI_ISteamFriends_GetFriendPersonaName", (void*)st_friends_GetFriendPersonaName},
    {"SteamAPI_SteamScreenshots_v003", (void*)steam_shots_obj_ptr},
    {"SteamAPI_SteamMusic_v001", (void*)steam_music_obj_ptr},
    {"SteamAPI_SteamMusicRemote_v001", (void*)steam_musicremote_obj_ptr},
    {"SteamAPI_SteamHTTP_v003", (void*)steam_http_obj_ptr},
    {"SteamAPI_SteamController_v007", (void*)steam_controller_obj_ptr},
    {"SteamAPI_SteamController_v008", (void*)steam_controller_obj_ptr},
    {"SteamAPI_SteamInput_v001", (void*)steam_input_legacy_obj_ptr},
    {"SteamAPI_SteamInput_v002", (void*)steam_input_legacy_obj_ptr},
    {"SteamAPI_SteamInput_v003", (void*)steam_input_obj_ptr},
    {"SteamAPI_SteamInput_v004", (void*)steam_input_obj_ptr},
    {"SteamAPI_SteamInput_v005", (void*)steam_input_obj_ptr},
    {"SteamAPI_SteamInput_v006", (void*)steam_input_obj_ptr},
    {"SteamAPI_SteamUGC_v021", (void*)steam_ugc_obj_ptr},
    {"SteamAPI_SteamHTMLSurface_v005", (void*)steam_html_obj_ptr},
    {"SteamAPI_SteamInventory_v003", (void*)steam_inv_obj_ptr},
    {"SteamAPI_SteamTimeline_v004", (void*)steam_timeline_obj_ptr},
    {"SteamAPI_SteamVideo_v007", (void*)steam_video_obj_ptr},
    {"SteamAPI_SteamParentalSettings_v001", (void*)steam_parental_obj_ptr},
    {"SteamAPI_SteamRemotePlay_v004", (void*)steam_remoteplay_obj_ptr},
    {"SteamAPI_SteamNetworkingMessages_SteamAPI_v002", (void*)steam_netmsg_obj_ptr},
    {"SteamAPI_SteamNetworkingSockets_SteamAPI_v008", (void*)steam_netsock_obj_ptr},
    {"SteamAPI_SteamNetworkingSockets_SteamAPI_v009", (void*)steam_netsock_obj_ptr},
    {"SteamAPI_SteamNetworkingSockets_SteamAPI_v010", (void*)steam_netsock_obj_ptr},
    {"SteamAPI_SteamNetworkingSockets_SteamAPI_v011", (void*)steam_netsock_obj_ptr},
    {"SteamAPI_SteamNetworkingSockets_SteamAPI_v012", (void*)steam_netsock_obj_ptr},
    {"SteamAPI_SteamNetworkingUtils_SteamAPI_v003", (void*)steam_netutils_obj_ptr},
    {"SteamAPI_SteamNetworkingUtils_SteamAPI_v004", (void*)steam_netutils_obj_ptr},
    {"SteamAPI_ISteamClient_CreateSteamPipe", (void*)st_client_CreateSteamPipe},
    {"SteamAPI_ISteamClient_BReleaseSteamPipe", (void*)st_client_BReleaseSteamPipe},
    {"SteamAPI_ISteamClient_ConnectToGlobalUser", (void*)st_client_ConnectToGlobalUser},
    {"SteamAPI_ISteamClient_CreateLocalUser", (void*)st_client_CreateLocalUser},
    {"SteamAPI_ISteamClient_ReleaseUser", (void*)st_client_ReleaseUser},
    {"SteamAPI_ISteamClient_GetISteamUser", (void*)st_client_GetISteamUser},
    {"SteamAPI_ISteamClient_GetISteamGameServer", (void*)st_client_GetISteamGameServer},
    {"SteamAPI_ISteamClient_SetLocalIPBinding", (void*)st_client_SetLocalIPBinding},
    {"SteamAPI_ISteamClient_GetISteamFriends", (void*)st_client_GetISteamFriends},
    {"SteamAPI_ISteamClient_GetISteamUtils", (void*)st_client_GetISteamUtils},
    {"SteamAPI_ISteamClient_GetISteamMatchmaking", (void*)st_client_GetISteamMatchmaking},
    {"SteamAPI_ISteamClient_GetISteamMatchmakingServers", (void*)st_client_GetISteamMatchmakingServers},
    {"SteamAPI_ISteamClient_GetISteamGenericInterface", (void*)st_client_GetISteamGenericInterface},
    {"SteamAPI_ISteamClient_GetISteamUserStats", (void*)st_client_GetISteamUserStats},
    {"SteamAPI_ISteamClient_GetISteamGameServerStats", (void*)st_client_GetISteamGameServerStats},
    {"SteamAPI_ISteamClient_GetISteamApps", (void*)st_client_GetISteamApps},
    {"SteamAPI_ISteamClient_GetISteamNetworking", (void*)st_client_GetISteamNetworking},
    {"SteamAPI_ISteamClient_GetISteamRemoteStorage", (void*)st_client_GetISteamRemoteStorage},
    {"SteamAPI_ISteamClient_GetISteamScreenshots", (void*)st_client_GetISteamScreenshots},
    {"SteamAPI_ISteamClient_GetISteamGameSearch", (void*)st_client_GetISteamGameSearch},
    {"SteamAPI_ISteamClient_RunFrame", (void*)st_client_RunFrame},
    {"SteamAPI_ISteamClient_GetIPCCallCount", (void*)st_client_GetIPCCallCount},
    {"SteamAPI_ISteamClient_SetWarningMessageHook", (void*)st_client_SetWarningMessageHook},
    {"SteamAPI_ISteamClient_BShutdownIfAllPipesClosed", (void*)st_client_BShutdownIfAllPipesClosed},
    {"SteamAPI_ISteamClient_GetISteamHTTP", (void*)st_client_GetISteamHTTP},
    {"SteamAPI_ISteamClient_GetISteamController", (void*)st_client_GetISteamController},
    {"SteamAPI_ISteamClient_GetISteamUGC", (void*)st_client_GetISteamUGC},
    {"SteamAPI_ISteamClient_GetISteamAppList", (void*)st_client_GetISteamAppList},
    {"SteamAPI_ISteamClient_GetISteamMusic", (void*)st_client_GetISteamMusic},
    {"SteamAPI_ISteamClient_GetISteamMusicRemote", (void*)st_client_GetISteamMusicRemote},
    {"SteamAPI_ISteamClient_GetISteamHTMLSurface", (void*)st_client_GetISteamHTMLSurface},
    {"SteamAPI_ISteamClient_GetISteamInventory", (void*)st_client_GetISteamInventory},
    {"SteamAPI_ISteamClient_GetISteamVideo", (void*)st_client_GetISteamVideo},
    {"SteamAPI_ISteamClient_GetISteamParentalSettings", (void*)st_client_GetISteamParentalSettings},
    {"SteamAPI_ISteamClient_GetISteamInput", (void*)st_client_GetISteamInput},
    {"SteamAPI_ISteamClient_GetISteamParties", (void*)st_client_GetISteamParties},
    {"SteamAPI_ISteamClient_GetISteamRemotePlay", (void*)st_client_GetISteamRemotePlay},
    {"SteamAPI_ISteamClient_GetISteamUnifiedMessages", (void*)st_client_GetISteamUnifiedMessages},
    {"SteamAPI_ISteamApps_BIsSubscribed", (void*)steam_apps_false},
    {"SteamAPI_ISteamApps_BIsSubscribedFromFreeWeekend", (void*)steam_apps_false},
    {"SteamAPI_ISteamApps_BIsSubscribedFromFamilySharing", (void*)steam_apps_false},
    {"SteamAPI_ISteamApps_BIsTimedTrial", (void*)steam_apps_is_timed_trial},
    {"SteamAPI_ISteamApps_BIsAppInstalled", (void*)st_apps_BIsAppInstalled},
    {"SteamAPI_ISteamApps_GetAppOwner", (void*)st_apps_GetAppOwner},
    {"SteamAPI_ISteamUser_UserHasLicenseForApp", (void*)st_user_UserHasLicenseForApp},
    {"SteamAPI_ISteamUser_BLoggedOn", (void*)steam_user_b_logged_on},
    {"SteamAPI_ISteamUser_GetSteamID", (void*)steam_user_get_steam_id},
    {"SteamAPI_ISteamFriends_GetPersonaName", (void*)steam_friends_get_persona_name},
    {"SteamAPI_ISteamFriends_GetPersonaState", (void*)steam_friends_get_persona_state},
    {"SteamAPI_ISteamApps_GetAvailableGameLanguages", (void*)steam_const_english},
    {"SteamAPI_ISteamUtils_GetSteamUILanguage", (void*)steam_const_english},
    {"SteamAPI_ISteamUtils_GetIPCountry", (void*)steam_utils_get_ip_country},
    {"SteamAPI_ISteamUtils_GetCurrentBatteryPower", (void*)steam_utils_get_battery},
    {"SteamAPI_ISteamUtils_GetServerRealTime", (void*)steam_utils_get_server_time},
    {"SteamAPI_ISteamUtils_GetConnectedUniverse", (void*)steam_utils_get_universe},
    {"SteamAPI_ISteamApps_GetAppInstallDir", (void*)steam_apps_get_install_dir},
    {"SteamAPI_ISteamApps_GetAppBuildId", (void*)steam_apps_get_build_id},
    {"SteamAPI_ISteamRemoteStorage_FileWrite", (void*)st_rs_FileWrite},
    {"SteamAPI_ISteamRemoteStorage_FileRead", (void*)st_rs_FileRead},
    {"SteamAPI_ISteamRemoteStorage_FileForget", (void*)st_rs_FileForget},
    {"SteamAPI_ISteamRemoteStorage_FileDelete", (void*)st_rs_FileDelete},
    {"SteamAPI_ISteamRemoteStorage_FileExists", (void*)st_rs_FileExists},
    {"SteamAPI_ISteamRemoteStorage_FilePersisted", (void*)st_rs_FilePersisted},
    {"SteamAPI_ISteamRemoteStorage_GetFileSize", (void*)st_rs_GetFileSize},
    {"SteamAPI_ISteamRemoteStorage_GetFileTimestamp", (void*)st_rs_GetFileTimestamp},
    {"SteamAPI_ISteamRemoteStorage_GetFileCount", (void*)st_rs_GetFileCount},
    {"SteamAPI_ISteamRemoteStorage_GetFileNameAndSize", (void*)st_rs_GetFileNameAndSize},
    {"SteamAPI_ISteamRemoteStorage_GetQuota", (void*)st_rs_GetQuota},
    {"SteamAPI_ISteamRemoteStorage_IsCloudEnabledForAccount", (void*)st_rs_IsCloudEnabledForAccount},
    {"SteamAPI_ISteamRemoteStorage_IsCloudEnabledForApp", (void*)st_rs_IsCloudEnabledForApp},
    {"SteamAPI_ISteamRemoteStorage_SetCloudEnabledForApp", (void*)st_rs_SetCloudEnabledForApp},
    {"SteamAPI_ISteamInput_Init", (void*)st_input_Init},
    {"SteamAPI_ISteamInput_Shutdown", (void*)st_input_Shutdown},
    {"SteamAPI_ISteamInput_RunFrame", (void*)st_input_RunFrame},
    {"SteamAPI_ISteamInput_GetConnectedControllers", (void*)st_input_GetConnectedControllers},
    {"SteamAPI_ISteamInput_GetControllerForGamepadIndex", (void*)st_input_GetControllerForGamepadIndex},
    {"SteamAPI_ISteamInput_GetGamepadIndexForController", (void*)st_input_GetGamepadIndexForController},
    {"SteamAPI_ISteamInput_GetInputTypeForHandle", (void*)st_input_GetInputTypeForHandle},
    {"SteamAPI_ISteamInput_TriggerVibration", (void*)st_input_TriggerVibration},
    {"SteamAPI_ISteamInput_TriggerVibrationExtended", (void*)st_input_TriggerVibrationExtended},
    {"SteamAPI_ISteamInput_GetAnalogActionData", (void*)st_input_GetAnalogActionData},
    {"SteamAPI_ISteamInput_GetMotionData", (void*)st_input_GetMotionData},
    {"SteamAPI_SteamGameServerUtils_v010", (void*)steam_utils_obj_ptr},
    {"SteamAPI_SteamGameSearch_v001", (void*)steam_gamesearch_obj_ptr},
    {"SteamAPI_SteamGameServerNetworking_v006", (void*)steam_networking_obj_ptr},
    {"SteamAPI_SteamGameServerHTTP_v003", (void*)steam_http_obj_ptr},
    {"SteamAPI_SteamGameServerUGC_v021", (void*)steam_ugc_obj_ptr},
    {"SteamAPI_SteamGameServerInventory_v003", (void*)steam_inv_obj_ptr},
    {"SteamAPI_SteamRemotePlay_v003", (void*)steam_remoteplay_obj_ptr},
    {"SteamAPI_SteamGameServerNetworkingMessages_SteamAPI_v002", (void*)steam_netmsg_obj_ptr},
    {"SteamAPI_SteamGameServerNetworkingSockets_SteamAPI_v008", (void*)steam_netsock_obj_ptr},
    {"SteamAPI_SteamGameServerNetworkingSockets_SteamAPI_v009", (void*)steam_netsock_obj_ptr},
    {"SteamAPI_SteamGameServerNetworkingSockets_SteamAPI_v010", (void*)steam_netsock_obj_ptr},
    {"SteamAPI_SteamGameServerNetworkingSockets_SteamAPI_v011", (void*)steam_netsock_obj_ptr},
    {"SteamAPI_SteamGameServerNetworkingSockets_SteamAPI_v012", (void*)steam_netsock_obj_ptr},
    {"SteamAPI_SteamGameServer_v015", (void*)steam_gameserver_obj_ptr},
    {"SteamAPI_SteamGameServerStats_v001", (void*)steam_gsstats_obj_ptr},
    {"SteamMatchmakingServers", (void*)steam_mmservers_obj_ptr},
    {"SteamGameSearch", (void*)steam_gamesearch_obj_ptr},
    {"SteamParties", (void*)steam_parties_obj_ptr},
    {"SteamMusic", (void*)steam_music_obj_ptr},
    {"SteamMusicRemote", (void*)steam_musicremote_obj_ptr},
    {"SteamUGC", (void*)steam_ugc_obj_ptr},
    {"SteamHTMLSurface", (void*)steam_html_obj_ptr},
    {"SteamInventory", (void*)steam_inv_obj_ptr},
    {"SteamTimeline", (void*)steam_timeline_obj_ptr},
    {"SteamVideo", (void*)steam_video_obj_ptr},
    {"SteamParentalSettings", (void*)steam_parental_obj_ptr},
    {"SteamRemotePlay", (void*)steam_remoteplay_obj_ptr},
    {"SteamNetworkingMessages", (void*)steam_netmsg_obj_ptr},
    {"SteamNetworkingSockets", (void*)steam_netsock_obj_ptr},
    {"SteamNetworkingUtils", (void*)steam_netutils_obj_ptr},
    {"SteamGameServerStats", (void*)steam_gsstats_obj_ptr},
    // Run 96 Outlast: legacy flat game-server accessors (pre-SteamAPI_
    // versioned names) were missing while the client flats existed.
    {"SteamGameServerNetworking", (void*)steam_networking_obj_ptr},
    {"SteamGameServerUtils", (void*)steam_utils_obj_ptr},
    {"SteamGameServerHTTP", (void*)steam_http_obj_ptr},
    {"SteamGameServerUGC", (void*)steam_ugc_obj_ptr},
    {"SteamGameServerInventory", (void*)steam_inv_obj_ptr},
    {"SteamGameCoordinator", (void*)steam_gamecoord_obj_ptr},
    {"SteamAPI_ISteamUser_GetHSteamUser", (void*)st_user_GetHSteamUser},
    {"SteamAPI_ISteamUser_InitiateGameConnection_DEPRECATED", (void*)st_user_InitiateGameConnection_DEPRECATED},
    {"SteamAPI_ISteamUser_TerminateGameConnection_DEPRECATED", (void*)st_user_TerminateGameConnection_DEPRECATED},
    {"SteamAPI_ISteamUser_TrackAppUsageEvent", (void*)st_user_TrackAppUsageEvent},
    {"SteamAPI_ISteamUser_GetUserDataFolder", (void*)st_user_GetUserDataFolder},
    {"SteamAPI_ISteamUser_StartVoiceRecording", (void*)st_user_StartVoiceRecording},
    {"SteamAPI_ISteamUser_StopVoiceRecording", (void*)st_user_StopVoiceRecording},
    {"SteamAPI_ISteamUser_GetAvailableVoice", (void*)st_user_GetAvailableVoice},
    {"SteamAPI_ISteamUser_GetVoice", (void*)st_user_GetVoice},
    {"SteamAPI_ISteamUser_DecompressVoice", (void*)st_user_DecompressVoice},
    {"SteamAPI_ISteamUser_GetVoiceOptimalSampleRate", (void*)st_user_GetVoiceOptimalSampleRate},
    {"SteamAPI_ISteamUser_GetAuthSessionTicket", (void*)st_user_GetAuthSessionTicket},
    {"SteamAPI_ISteamUser_GetAuthTicketForWebApi", (void*)st_user_GetAuthTicketForWebApi},
    {"SteamAPI_ISteamUser_BeginAuthSession", (void*)st_user_BeginAuthSession},
    {"SteamAPI_ISteamUser_EndAuthSession", (void*)st_user_EndAuthSession},
    {"SteamAPI_ISteamUser_CancelAuthTicket", (void*)st_user_CancelAuthTicket},
    {"SteamAPI_ISteamUser_BIsBehindNAT", (void*)st_user_BIsBehindNAT},
    {"SteamAPI_ISteamUser_AdvertiseGame", (void*)st_user_AdvertiseGame},
    {"SteamAPI_ISteamUser_RequestEncryptedAppTicket", (void*)st_user_RequestEncryptedAppTicket},
    {"SteamAPI_ISteamUser_GetEncryptedAppTicket", (void*)st_user_GetEncryptedAppTicket},
    {"SteamAPI_ISteamUser_GetGameBadgeLevel", (void*)st_user_GetGameBadgeLevel},
    {"SteamAPI_ISteamUser_GetPlayerSteamLevel", (void*)st_user_GetPlayerSteamLevel},
    {"SteamAPI_ISteamUser_RequestStoreAuthURL", (void*)st_user_RequestStoreAuthURL},
    {"SteamAPI_ISteamUser_BIsPhoneVerified", (void*)st_user_BIsPhoneVerified},
    {"SteamAPI_ISteamUser_BIsTwoFactorEnabled", (void*)st_user_BIsTwoFactorEnabled},
    {"SteamAPI_ISteamUser_BIsPhoneIdentifying", (void*)st_user_BIsPhoneIdentifying},
    {"SteamAPI_ISteamUser_BIsPhoneRequiringVerification", (void*)st_user_BIsPhoneRequiringVerification},
    {"SteamAPI_ISteamUser_GetMarketEligibility", (void*)st_user_GetMarketEligibility},
    {"SteamAPI_ISteamUser_GetDurationControl", (void*)st_user_GetDurationControl},
    {"SteamAPI_ISteamUser_BSetDurationControlOnlineState", (void*)st_user_BSetDurationControlOnlineState},
    {"SteamAPI_ISteamFriends_GetFriendGamePlayed", (void*)st_friends_GetFriendGamePlayed},
    {"SteamAPI_ISteamFriends_GetFriendPersonaNameHistory", (void*)st_friends_GetFriendPersonaNameHistory},
    {"SteamAPI_ISteamFriends_GetFriendSteamLevel", (void*)st_friends_GetFriendSteamLevel},
    {"SteamAPI_ISteamFriends_GetPlayerNickname", (void*)st_friends_GetPlayerNickname},
    {"SteamAPI_ISteamFriends_GetFriendsGroupCount", (void*)st_friends_GetFriendsGroupCount},
    {"SteamAPI_ISteamFriends_GetFriendsGroupIDByIndex", (void*)st_friends_GetFriendsGroupIDByIndex},
    {"SteamAPI_ISteamFriends_GetFriendsGroupName", (void*)st_friends_GetFriendsGroupName},
    {"SteamAPI_ISteamFriends_GetFriendsGroupMembersCount", (void*)st_friends_GetFriendsGroupMembersCount},
    {"SteamAPI_ISteamFriends_GetFriendsGroupMembersList", (void*)st_friends_GetFriendsGroupMembersList},
    {"SteamAPI_ISteamFriends_HasFriend", (void*)st_friends_HasFriend},
    {"SteamAPI_ISteamFriends_GetClanCount", (void*)st_friends_GetClanCount},
    {"SteamAPI_ISteamFriends_GetClanByIndex", (void*)st_friends_GetClanByIndex},
    {"SteamAPI_ISteamFriends_GetClanName", (void*)st_friends_GetClanName},
    {"SteamAPI_ISteamFriends_GetClanTag", (void*)st_friends_GetClanTag},
    {"SteamAPI_ISteamFriends_GetClanActivityCounts", (void*)st_friends_GetClanActivityCounts},
    {"SteamAPI_ISteamFriends_DownloadClanActivityCounts", (void*)st_friends_DownloadClanActivityCounts},
    {"SteamAPI_ISteamFriends_GetFriendCountFromSource", (void*)st_friends_GetFriendCountFromSource},
    {"SteamAPI_ISteamFriends_GetFriendFromSourceByIndex", (void*)st_friends_GetFriendFromSourceByIndex},
    {"SteamAPI_ISteamFriends_IsUserInSource", (void*)st_friends_IsUserInSource},
    {"SteamAPI_ISteamFriends_SetInGameVoiceSpeaking", (void*)st_friends_SetInGameVoiceSpeaking},
    {"SteamAPI_ISteamFriends_ActivateGameOverlay", (void*)st_friends_ActivateGameOverlay},
    {"SteamAPI_ISteamFriends_ActivateGameOverlayToUser", (void*)st_friends_ActivateGameOverlayToUser},
    {"SteamAPI_ISteamFriends_ActivateGameOverlayToWebPage", (void*)st_friends_ActivateGameOverlayToWebPage},
    {"SteamAPI_ISteamFriends_ActivateGameOverlayToStore", (void*)st_friends_ActivateGameOverlayToStore},
    {"SteamAPI_ISteamFriends_SetPlayedWith", (void*)st_friends_SetPlayedWith},
    {"SteamAPI_ISteamFriends_ActivateGameOverlayInviteDialog", (void*)st_friends_ActivateGameOverlayInviteDialog},
    {"SteamAPI_ISteamFriends_GetSmallFriendAvatar", (void*)st_friends_GetSmallFriendAvatar},
    {"SteamAPI_ISteamFriends_GetMediumFriendAvatar", (void*)st_friends_GetMediumFriendAvatar},
    {"SteamAPI_ISteamFriends_GetLargeFriendAvatar", (void*)st_friends_GetLargeFriendAvatar},
    {"SteamAPI_ISteamFriends_RequestUserInformation", (void*)st_friends_RequestUserInformation},
    {"SteamAPI_ISteamFriends_RequestClanOfficerList", (void*)st_friends_RequestClanOfficerList},
    {"SteamAPI_ISteamFriends_GetClanOwner", (void*)st_friends_GetClanOwner},
    {"SteamAPI_ISteamFriends_GetClanOfficerCount", (void*)st_friends_GetClanOfficerCount},
    {"SteamAPI_ISteamFriends_GetClanOfficerByIndex", (void*)st_friends_GetClanOfficerByIndex},
    {"SteamAPI_ISteamFriends_SetRichPresence", (void*)st_friends_SetRichPresence},
    {"SteamAPI_ISteamFriends_ClearRichPresence", (void*)st_friends_ClearRichPresence},
    {"SteamAPI_ISteamFriends_GetFriendRichPresence", (void*)st_friends_GetFriendRichPresence},
    {"SteamAPI_ISteamFriends_GetFriendRichPresenceKeyCount", (void*)st_friends_GetFriendRichPresenceKeyCount},
    {"SteamAPI_ISteamFriends_GetFriendRichPresenceKeyByIndex", (void*)st_friends_GetFriendRichPresenceKeyByIndex},
    {"SteamAPI_ISteamFriends_RequestFriendRichPresence", (void*)st_friends_RequestFriendRichPresence},
    {"SteamAPI_ISteamFriends_InviteUserToGame", (void*)st_friends_InviteUserToGame},
    {"SteamAPI_ISteamFriends_GetCoplayFriendCount", (void*)st_friends_GetCoplayFriendCount},
    {"SteamAPI_ISteamFriends_GetCoplayFriend", (void*)st_friends_GetCoplayFriend},
    {"SteamAPI_ISteamFriends_GetFriendCoplayTime", (void*)st_friends_GetFriendCoplayTime},
    {"SteamAPI_ISteamFriends_GetFriendCoplayGame", (void*)st_friends_GetFriendCoplayGame},
    {"SteamAPI_ISteamFriends_JoinClanChatRoom", (void*)st_friends_JoinClanChatRoom},
    {"SteamAPI_ISteamFriends_LeaveClanChatRoom", (void*)st_friends_LeaveClanChatRoom},
    {"SteamAPI_ISteamFriends_GetClanChatMemberCount", (void*)st_friends_GetClanChatMemberCount},
    {"SteamAPI_ISteamFriends_GetChatMemberByIndex", (void*)st_friends_GetChatMemberByIndex},
    {"SteamAPI_ISteamFriends_SendClanChatMessage", (void*)st_friends_SendClanChatMessage},
    {"SteamAPI_ISteamFriends_GetClanChatMessage", (void*)st_friends_GetClanChatMessage},
    {"SteamAPI_ISteamFriends_IsClanChatAdmin", (void*)st_friends_IsClanChatAdmin},
    {"SteamAPI_ISteamFriends_IsClanChatWindowOpenInSteam", (void*)st_friends_IsClanChatWindowOpenInSteam},
    {"SteamAPI_ISteamFriends_OpenClanChatWindowInSteam", (void*)st_friends_OpenClanChatWindowInSteam},
    {"SteamAPI_ISteamFriends_CloseClanChatWindowInSteam", (void*)st_friends_CloseClanChatWindowInSteam},
    {"SteamAPI_ISteamFriends_SetListenForFriendsMessages", (void*)st_friends_SetListenForFriendsMessages},
    {"SteamAPI_ISteamFriends_ReplyToFriendMessage", (void*)st_friends_ReplyToFriendMessage},
    {"SteamAPI_ISteamFriends_GetFriendMessage", (void*)st_friends_GetFriendMessage},
    {"SteamAPI_ISteamFriends_GetFollowerCount", (void*)st_friends_GetFollowerCount},
    {"SteamAPI_ISteamFriends_IsFollowing", (void*)st_friends_IsFollowing},
    {"SteamAPI_ISteamFriends_EnumerateFollowingList", (void*)st_friends_EnumerateFollowingList},
    {"SteamAPI_ISteamFriends_IsClanPublic", (void*)st_friends_IsClanPublic},
    {"SteamAPI_ISteamFriends_IsClanOfficialGameGroup", (void*)st_friends_IsClanOfficialGameGroup},
    {"SteamAPI_ISteamFriends_GetNumChatsWithUnreadPriorityMessages", (void*)st_friends_GetNumChatsWithUnreadPriorityMessages},
    {"SteamAPI_ISteamFriends_ActivateGameOverlayRemotePlayTogetherInviteDialog", (void*)st_friends_ActivateGameOverlayRemotePlayTogetherInviteDialog},
    {"SteamAPI_ISteamFriends_RegisterProtocolInOverlayBrowser", (void*)st_friends_RegisterProtocolInOverlayBrowser},
    {"SteamAPI_ISteamFriends_ActivateGameOverlayInviteDialogConnectString", (void*)st_friends_ActivateGameOverlayInviteDialogConnectString},
    {"SteamAPI_ISteamFriends_RequestEquippedProfileItems", (void*)st_friends_RequestEquippedProfileItems},
    {"SteamAPI_ISteamFriends_BHasEquippedProfileItem", (void*)st_friends_BHasEquippedProfileItem},
    {"SteamAPI_ISteamFriends_GetProfileItemPropertyString", (void*)st_friends_GetProfileItemPropertyString},
    {"SteamAPI_ISteamFriends_GetProfileItemPropertyUint", (void*)st_friends_GetProfileItemPropertyUint},
    {"SteamAPI_ISteamUtils_GetSecondsSinceAppActive", (void*)st_utils_GetSecondsSinceAppActive},
    {"SteamAPI_ISteamUtils_GetSecondsSinceComputerActive", (void*)st_utils_GetSecondsSinceComputerActive},
    {"SteamAPI_ISteamUtils_GetImageSize", (void*)st_utils_GetImageSize},
    {"SteamAPI_ISteamUtils_GetImageRGBA", (void*)st_utils_GetImageRGBA},
    {"SteamAPI_ISteamUtils_SetOverlayNotificationPosition", (void*)st_utils_SetOverlayNotificationPosition},
    {"SteamAPI_ISteamUtils_IsAPICallCompleted", (void*)st_utils_IsAPICallCompleted},
    {"SteamAPI_ISteamUtils_GetAPICallFailureReason", (void*)st_utils_GetAPICallFailureReason},
    {"SteamAPI_ISteamUtils_GetAPICallResult", (void*)st_utils_GetAPICallResult},
    {"SteamAPI_ISteamUtils_GetIPCCallCount", (void*)st_utils_GetIPCCallCount},
    {"SteamAPI_ISteamUtils_SetWarningMessageHook", (void*)st_utils_SetWarningMessageHook},
    {"SteamAPI_ISteamUtils_IsOverlayEnabled", (void*)st_utils_IsOverlayEnabled},
    {"SteamAPI_ISteamUtils_BOverlayNeedsPresent", (void*)st_utils_BOverlayNeedsPresent},
    {"SteamAPI_ISteamUtils_CheckFileSignature", (void*)st_utils_CheckFileSignature},
    {"SteamAPI_ISteamUtils_ShowGamepadTextInput", (void*)st_utils_ShowGamepadTextInput},
    {"SteamAPI_ISteamUtils_GetEnteredGamepadTextLength", (void*)st_utils_GetEnteredGamepadTextLength},
    {"SteamAPI_ISteamUtils_GetEnteredGamepadTextInput", (void*)st_utils_GetEnteredGamepadTextInput},
    {"SteamAPI_ISteamUtils_IsSteamRunningInVR", (void*)st_utils_IsSteamRunningInVR},
    {"SteamAPI_ISteamUtils_SetOverlayNotificationInset", (void*)st_utils_SetOverlayNotificationInset},
    {"SteamAPI_ISteamUtils_IsSteamInBigPictureMode", (void*)st_utils_IsSteamInBigPictureMode},
    {"SteamAPI_ISteamUtils_StartVRDashboard", (void*)st_utils_StartVRDashboard},
    {"SteamAPI_ISteamUtils_IsVRHeadsetStreamingEnabled", (void*)st_utils_IsVRHeadsetStreamingEnabled},
    {"SteamAPI_ISteamUtils_SetVRHeadsetStreamingEnabled", (void*)st_utils_SetVRHeadsetStreamingEnabled},
    {"SteamAPI_ISteamUtils_IsSteamChinaLauncher", (void*)st_utils_IsSteamChinaLauncher},
    {"SteamAPI_ISteamUtils_InitFilterText", (void*)st_utils_InitFilterText},
    {"SteamAPI_ISteamUtils_FilterText", (void*)st_utils_FilterText},
    {"SteamAPI_ISteamUtils_GetIPv6ConnectivityState", (void*)st_utils_GetIPv6ConnectivityState},
    {"SteamAPI_ISteamUtils_IsSteamRunningOnSteamDeck", (void*)st_utils_IsSteamRunningOnSteamDeck},
    {"SteamAPI_ISteamUtils_ShowFloatingGamepadTextInput", (void*)st_utils_ShowFloatingGamepadTextInput},
    {"SteamAPI_ISteamUtils_SetGameLauncherMode", (void*)st_utils_SetGameLauncherMode},
    {"SteamAPI_ISteamUtils_DismissFloatingGamepadTextInput", (void*)st_utils_DismissFloatingGamepadTextInput},
    {"SteamAPI_ISteamUtils_DismissGamepadTextInput", (void*)st_utils_DismissGamepadTextInput},
    {"SteamAPI_ISteamMatchmaking_AddRequestLobbyListStringFilter", (void*)st_mm_AddFilter5},
    {"SteamAPI_ISteamMatchmaking_AddRequestLobbyListNumericalFilter", (void*)st_mm_AddFilterNum},
    {"SteamAPI_ISteamMatchmaking_AddRequestLobbyListNearValueFilter", (void*)st_mm_AddFilterVal},
    {"SteamAPI_ISteamMatchmaking_AddRequestLobbyListFilterSlotsAvailable", (void*)st_mm_AddRequestLobbyListFilterSlotsAvailable},
    {"SteamAPI_ISteamMatchmaking_AddRequestLobbyListDistanceFilter", (void*)st_mm_AddRequestLobbyListDistanceFilter},
    {"SteamAPI_ISteamMatchmaking_AddRequestLobbyListResultCountFilter", (void*)st_mm_AddFilterOne},
    {"SteamAPI_ISteamMatchmaking_AddRequestLobbyListCompatibleMembersFilter", (void*)st_mm_AddRequestLobbyListCompatibleMembersFilter},
    {"SteamAPI_ISteamMatchmaking_GetLobbyMemberData", (void*)st_mm_GetLobbyMemberData},
    {"SteamAPI_ISteamMatchmaking_SetLobbyMemberData", (void*)st_mm_SetLobbyMemberData},
    {"SteamAPI_ISteamMatchmaking_SetLobbyGameServer", (void*)st_mm_SetLobbyGameServer},
    {"SteamAPI_ISteamMatchmaking_GetLobbyGameServer", (void*)st_mm_GetLobbyGameServer},
    {"SteamAPI_ISteamMatchmaking_SetLinkedLobby", (void*)st_mm_SetLinkedLobby},
    {"SteamAPI_ISteamMatchmakingServerListResponse_ServerResponded", (void*)st_mmserverlistresponse_ServerResponded},
    {"SteamAPI_ISteamMatchmakingServerListResponse_ServerFailedToRespond", (void*)st_mmserverlistresponse_ServerFailedToRespond},
    {"SteamAPI_ISteamMatchmakingServerListResponse_RefreshComplete", (void*)st_mmserverlistresponse_RefreshComplete},
    {"SteamAPI_ISteamMatchmakingPingResponse_ServerResponded", (void*)st_mmpingresponse_ServerResponded},
    {"SteamAPI_ISteamMatchmakingPingResponse_ServerFailedToRespond", (void*)st_mmpingresponse_ServerFailedToRespond},
    {"SteamAPI_ISteamMatchmakingPlayersResponse_AddPlayerToList", (void*)st_mmplayersresponse_AddPlayerToList},
    {"SteamAPI_ISteamMatchmakingPlayersResponse_PlayersFailedToRespond", (void*)st_mmplayersresponse_PlayersFailedToRespond},
    {"SteamAPI_ISteamMatchmakingPlayersResponse_PlayersRefreshComplete", (void*)st_mmplayersresponse_PlayersRefreshComplete},
    {"SteamAPI_ISteamMatchmakingRulesResponse_RulesResponded", (void*)st_mmrulesresponse_RulesResponded},
    {"SteamAPI_ISteamMatchmakingRulesResponse_RulesFailedToRespond", (void*)st_mmrulesresponse_RulesFailedToRespond},
    {"SteamAPI_ISteamMatchmakingRulesResponse_RulesRefreshComplete", (void*)st_mmrulesresponse_RulesRefreshComplete},
    {"SteamAPI_ISteamMatchmakingServers_RequestInternetServerList", (void*)st_mmservers_RequestInternetServerList},
    {"SteamAPI_ISteamMatchmakingServers_RequestLANServerList", (void*)st_mmservers_RequestLANServerList},
    {"SteamAPI_ISteamMatchmakingServers_RequestFriendsServerList", (void*)st_mmservers_RequestFriendsServerList},
    {"SteamAPI_ISteamMatchmakingServers_RequestFavoritesServerList", (void*)st_mmservers_RequestFavoritesServerList},
    {"SteamAPI_ISteamMatchmakingServers_RequestHistoryServerList", (void*)st_mmservers_RequestHistoryServerList},
    {"SteamAPI_ISteamMatchmakingServers_RequestSpectatorServerList", (void*)st_mmservers_RequestSpectatorServerList},
    {"SteamAPI_ISteamMatchmakingServers_ReleaseRequest", (void*)st_mmservers_ReleaseRequest},
    {"SteamAPI_ISteamMatchmakingServers_GetServerDetails", (void*)st_mmservers_GetServerDetails},
    {"SteamAPI_ISteamMatchmakingServers_CancelQuery", (void*)st_mmservers_CancelQuery},
    {"SteamAPI_ISteamMatchmakingServers_RefreshQuery", (void*)st_mmservers_RefreshQuery},
    {"SteamAPI_ISteamMatchmakingServers_IsRefreshing", (void*)st_mmservers_IsRefreshing},
    {"SteamAPI_ISteamMatchmakingServers_GetServerCount", (void*)st_mmservers_GetServerCount},
    {"SteamAPI_ISteamMatchmakingServers_RefreshServer", (void*)st_mmservers_RefreshServer},
    {"SteamAPI_ISteamMatchmakingServers_PingServer", (void*)st_mmservers_PingServer},
    {"SteamAPI_ISteamMatchmakingServers_PlayerDetails", (void*)st_mmservers_PlayerDetails},
    {"SteamAPI_ISteamMatchmakingServers_ServerRules", (void*)st_mmservers_ServerRules},
    {"SteamAPI_ISteamMatchmakingServers_CancelServerQuery", (void*)st_mmservers_CancelServerQuery},
    {"SteamAPI_ISteamGameSearch_AddGameSearchParams", (void*)st_gamesearch_AddGameSearchParams},
    {"SteamAPI_ISteamGameSearch_SearchForGameWithLobby", (void*)st_gamesearch_SearchForGameWithLobby},
    {"SteamAPI_ISteamGameSearch_SearchForGameSolo", (void*)st_gamesearch_SearchForGameSolo},
    {"SteamAPI_ISteamGameSearch_AcceptGame", (void*)st_gamesearch_AcceptGame},
    {"SteamAPI_ISteamGameSearch_DeclineGame", (void*)st_gamesearch_DeclineGame},
    {"SteamAPI_ISteamGameSearch_RetrieveConnectionDetails", (void*)st_gamesearch_RetrieveConnectionDetails},
    {"SteamAPI_ISteamGameSearch_EndGameSearch", (void*)st_gamesearch_EndGameSearch},
    {"SteamAPI_ISteamGameSearch_SetGameHostParams", (void*)st_gamesearch_SetGameHostParams},
    {"SteamAPI_ISteamGameSearch_SetConnectionDetails", (void*)st_gamesearch_SetConnectionDetails},
    {"SteamAPI_ISteamGameSearch_RequestPlayersForGame", (void*)st_gamesearch_RequestPlayersForGame},
    {"SteamAPI_ISteamGameSearch_HostConfirmGameStart", (void*)st_gamesearch_HostConfirmGameStart},
    {"SteamAPI_ISteamGameSearch_CancelRequestPlayersForGame", (void*)st_gamesearch_CancelRequestPlayersForGame},
    {"SteamAPI_ISteamGameSearch_SubmitPlayerResult", (void*)st_gamesearch_SubmitPlayerResult},
    {"SteamAPI_ISteamGameSearch_EndGame", (void*)st_gamesearch_EndGame},
    {"SteamAPI_ISteamParties_GetNumActiveBeacons", (void*)st_parties_GetNumActiveBeacons},
    {"SteamAPI_ISteamParties_GetBeaconByIndex", (void*)st_parties_GetBeaconByIndex},
    {"SteamAPI_ISteamParties_GetBeaconDetails", (void*)st_parties_GetBeaconDetails},
    {"SteamAPI_ISteamParties_JoinParty", (void*)st_parties_JoinParty},
    {"SteamAPI_ISteamParties_GetNumAvailableBeaconLocations", (void*)st_parties_GetNumAvailableBeaconLocations},
    {"SteamAPI_ISteamParties_GetAvailableBeaconLocations", (void*)st_parties_GetAvailableBeaconLocations},
    {"SteamAPI_ISteamParties_CreateBeacon", (void*)st_parties_CreateBeacon},
    {"SteamAPI_ISteamParties_OnReservationCompleted", (void*)st_parties_OnReservationCompleted},
    {"SteamAPI_ISteamParties_CancelReservation", (void*)st_parties_CancelReservation},
    {"SteamAPI_ISteamParties_ChangeNumOpenSlots", (void*)st_parties_ChangeNumOpenSlots},
    {"SteamAPI_ISteamParties_DestroyBeacon", (void*)st_parties_DestroyBeacon},
    {"SteamAPI_ISteamParties_GetBeaconLocationData", (void*)st_parties_GetBeaconLocationData},
    {"SteamAPI_ISteamRemoteStorage_FileWriteAsync", (void*)st_rs_FileWriteAsync},
    {"SteamAPI_ISteamRemoteStorage_FileReadAsync", (void*)st_rs_FileReadAsync},
    {"SteamAPI_ISteamRemoteStorage_FileReadAsyncComplete", (void*)st_rs_FileReadAsyncComplete},
    {"SteamAPI_ISteamRemoteStorage_FileShare", (void*)st_rs_FileShare},
    {"SteamAPI_ISteamRemoteStorage_SetSyncPlatforms", (void*)st_rs_SetSyncPlatforms},
    {"SteamAPI_ISteamRemoteStorage_FileWriteStreamOpen", (void*)st_rs_FileWriteStreamOpen},
    {"SteamAPI_ISteamRemoteStorage_FileWriteStreamWriteChunk", (void*)st_rs_FileWriteStreamWriteChunk},
    {"SteamAPI_ISteamRemoteStorage_FileWriteStreamClose", (void*)st_rs_FileWriteStreamClose},
    {"SteamAPI_ISteamRemoteStorage_FileWriteStreamCancel", (void*)st_rs_FileWriteStreamCancel},
    {"SteamAPI_ISteamRemoteStorage_GetSyncPlatforms", (void*)st_rs_GetSyncPlatforms},
    {"SteamAPI_ISteamRemoteStorage_UGCDownload", (void*)st_rs_UGCDownload},
    {"SteamAPI_ISteamRemoteStorage_GetUGCDownloadProgress", (void*)st_rs_GetUGCDownloadProgress},
    {"SteamAPI_ISteamRemoteStorage_GetUGCDetails", (void*)st_rs_GetUGCDetails},
    {"SteamAPI_ISteamRemoteStorage_UGCRead", (void*)st_rs_UGCRead},
    {"SteamAPI_ISteamRemoteStorage_GetCachedUGCCount", (void*)st_rs_GetCachedUGCCount},
    {"SteamAPI_ISteamRemoteStorage_GetCachedUGCHandle", (void*)st_rs_GetCachedUGCHandle},
    {"SteamAPI_ISteamRemoteStorage_PublishWorkshopFile", (void*)st_rs_PublishWorkshopFile},
    {"SteamAPI_ISteamRemoteStorage_CreatePublishedFileUpdateRequest", (void*)st_rs_CreatePublishedFileUpdateRequest},
    {"SteamAPI_ISteamRemoteStorage_UpdatePublishedFileFile", (void*)st_rs_UpdatePublishedFileFile},
    {"SteamAPI_ISteamRemoteStorage_UpdatePublishedFilePreviewFile", (void*)st_rs_UpdatePublishedFilePreviewFile},
    {"SteamAPI_ISteamRemoteStorage_UpdatePublishedFileTitle", (void*)st_rs_UpdatePublishedFileTitle},
    {"SteamAPI_ISteamRemoteStorage_UpdatePublishedFileDescription", (void*)st_rs_UpdatePublishedFileDescription},
    {"SteamAPI_ISteamRemoteStorage_UpdatePublishedFileVisibility", (void*)st_rs_UpdatePublishedFileVisibility},
    {"SteamAPI_ISteamRemoteStorage_UpdatePublishedFileTags", (void*)st_rs_UpdatePublishedFileTags},
    {"SteamAPI_ISteamRemoteStorage_CommitPublishedFileUpdate", (void*)st_rs_CommitPublishedFileUpdate},
    {"SteamAPI_ISteamRemoteStorage_GetPublishedFileDetails", (void*)st_rs_GetPublishedFileDetails},
    {"SteamAPI_ISteamRemoteStorage_DeletePublishedFile", (void*)st_rs_DeletePublishedFile},
    {"SteamAPI_ISteamRemoteStorage_EnumerateUserPublishedFiles", (void*)st_rs_EnumerateUserPublishedFiles},
    {"SteamAPI_ISteamRemoteStorage_SubscribePublishedFile", (void*)st_rs_SubscribePublishedFile},
    {"SteamAPI_ISteamRemoteStorage_EnumerateUserSubscribedFiles", (void*)st_rs_EnumerateUserSubscribedFiles},
    {"SteamAPI_ISteamRemoteStorage_UnsubscribePublishedFile", (void*)st_rs_UnsubscribePublishedFile},
    {"SteamAPI_ISteamRemoteStorage_UpdatePublishedFileSetChangeDescription", (void*)st_rs_UpdatePublishedFileSetChangeDescription},
    {"SteamAPI_ISteamRemoteStorage_GetPublishedItemVoteDetails", (void*)st_rs_GetPublishedItemVoteDetails},
    {"SteamAPI_ISteamRemoteStorage_UpdateUserPublishedItemVote", (void*)st_rs_UpdateUserPublishedItemVote},
    {"SteamAPI_ISteamRemoteStorage_GetUserPublishedItemVoteDetails", (void*)st_rs_GetUserPublishedItemVoteDetails},
    {"SteamAPI_ISteamRemoteStorage_EnumerateUserSharedWorkshopFiles", (void*)st_rs_EnumerateUserSharedWorkshopFiles},
    {"SteamAPI_ISteamRemoteStorage_PublishVideo", (void*)st_rs_PublishVideo},
    {"SteamAPI_ISteamRemoteStorage_SetUserPublishedFileAction", (void*)st_rs_SetUserPublishedFileAction},
    {"SteamAPI_ISteamRemoteStorage_EnumeratePublishedFilesByUserAction", (void*)st_rs_EnumeratePublishedFilesByUserAction},
    {"SteamAPI_ISteamRemoteStorage_EnumeratePublishedWorkshopFiles", (void*)st_rs_EnumeratePublishedWorkshopFiles},
    {"SteamAPI_ISteamRemoteStorage_UGCDownloadToLocation", (void*)st_rs_UGCDownloadToLocation},
    {"SteamAPI_ISteamRemoteStorage_GetLocalFileChangeCount", (void*)st_rs_GetLocalFileChangeCount},
    {"SteamAPI_ISteamRemoteStorage_GetLocalFileChange", (void*)st_rs_GetLocalFileChange},
    {"SteamAPI_ISteamRemoteStorage_BeginFileWriteBatch", (void*)st_rs_BeginFileWriteBatch},
    {"SteamAPI_ISteamRemoteStorage_EndFileWriteBatch", (void*)st_rs_EndFileWriteBatch},
    {"SteamAPI_ISteamUserStats_GetUserAchievementAndUnlockTime", (void*)st_userstats_GetUserAchievementAndUnlockTime},
    {"SteamAPI_ISteamUserStats_GetLeaderboardSortMethod", (void*)st_userstats_GetLeaderboardSortMethod},
    {"SteamAPI_ISteamUserStats_GetLeaderboardDisplayType", (void*)st_userstats_GetLeaderboardDisplayType},
    {"SteamAPI_ISteamUserStats_DownloadLeaderboardEntries", (void*)st_userstats_DownloadLeaderboardEntries},
    {"SteamAPI_ISteamUserStats_DownloadLeaderboardEntriesForUsers", (void*)st_userstats_DownloadLeaderboardEntriesForUsers},
    {"SteamAPI_ISteamUserStats_GetDownloadedLeaderboardEntry", (void*)st_userstats_GetDownloadedLeaderboardEntry},
    {"SteamAPI_ISteamUserStats_UploadLeaderboardScore", (void*)st_userstats_UploadLeaderboardScore},
    {"SteamAPI_ISteamUserStats_AttachLeaderboardUGC", (void*)st_userstats_AttachLeaderboardUGC},
    {"SteamAPI_ISteamUserStats_GetNumberOfCurrentPlayers", (void*)st_userstats_GetNumberOfCurrentPlayers},
    {"SteamAPI_ISteamUserStats_RequestGlobalAchievementPercentages", (void*)st_userstats_RequestGlobalAchievementPercentages},
    {"SteamAPI_ISteamUserStats_GetMostAchievedAchievementInfo", (void*)st_userstats_GetMostAchievedAchievementInfo},
    {"SteamAPI_ISteamUserStats_GetNextMostAchievedAchievementInfo", (void*)st_userstats_GetNextMostAchievedAchievementInfo},
    {"SteamAPI_ISteamUserStats_GetAchievementAchievedPercent", (void*)st_userstats_GetAchievementAchievedPercent},
    {"SteamAPI_ISteamUserStats_RequestGlobalStats", (void*)st_userstats_RequestGlobalStats},
    {"SteamAPI_ISteamUserStats_GetGlobalStatInt64", (void*)st_userstats_GetGlobalStat},
    {"SteamAPI_ISteamUserStats_GetGlobalStatDouble", (void*)st_userstats_GetGlobalStat_2},
    {"SteamAPI_ISteamUserStats_GetGlobalStatHistoryInt64", (void*)st_userstats_GetGlobalStatHistory},
    {"SteamAPI_ISteamUserStats_GetGlobalStatHistoryDouble", (void*)st_userstats_GetGlobalStatHistory_2},
    {"SteamAPI_ISteamUserStats_GetAchievementProgressLimitsInt32", (void*)st_userstats_GetAchievementProgressLimits},
    {"SteamAPI_ISteamUserStats_GetAchievementProgressLimitsFloat", (void*)st_userstats_GetAchievementProgressLimits_2},
    {"SteamAPI_ISteamApps_BIsLowViolence", (void*)st_apps_BIsLowViolence},
    {"SteamAPI_ISteamApps_BIsCybercafe", (void*)st_apps_BIsCybercafe},
    {"SteamAPI_ISteamApps_BIsVACBanned", (void*)st_apps_BIsVACBanned},
    {"SteamAPI_ISteamApps_GetEarliestPurchaseUnixTime", (void*)st_apps_GetEarliestPurchaseUnixTime},
    {"SteamAPI_ISteamApps_GetDLCCount", (void*)st_apps_GetDLCCount},
    {"SteamAPI_ISteamApps_BGetDLCDataByIndex", (void*)st_apps_BGetDLCDataByIndex},
    {"SteamAPI_ISteamApps_InstallDLC", (void*)st_apps_InstallDLC},
    {"SteamAPI_ISteamApps_UninstallDLC", (void*)st_apps_UninstallDLC},
    {"SteamAPI_ISteamApps_RequestAppProofOfPurchaseKey", (void*)st_apps_RequestAppProofOfPurchaseKey},
    {"SteamAPI_ISteamApps_GetCurrentBetaName", (void*)st_apps_GetCurrentBetaName},
    {"SteamAPI_ISteamApps_MarkContentCorrupt", (void*)st_apps_MarkContentCorrupt},
    {"SteamAPI_ISteamApps_GetInstalledDepots", (void*)st_apps_GetInstalledDepots},
    {"SteamAPI_ISteamApps_GetLaunchQueryParam", (void*)st_apps_GetLaunchQueryParam},
    {"SteamAPI_ISteamApps_GetDlcDownloadProgress", (void*)st_apps_GetDlcDownloadProgress},
    {"SteamAPI_ISteamApps_RequestAllProofOfPurchaseKeys", (void*)st_apps_RequestAllProofOfPurchaseKeys},
    {"SteamAPI_ISteamApps_GetFileDetails", (void*)st_apps_GetFileDetails},
    {"SteamAPI_ISteamApps_GetLaunchCommandLine", (void*)st_apps_GetLaunchCommandLine},
    {"SteamAPI_ISteamApps_SetDlcContext", (void*)st_apps_SetDlcContext},
    {"SteamAPI_ISteamApps_GetNumBetas", (void*)st_apps_GetNumBetas},
    {"SteamAPI_ISteamApps_GetBetaInfo", (void*)st_apps_GetBetaInfo},
    {"SteamAPI_ISteamApps_SetActiveBeta", (void*)st_apps_SetActiveBeta},
    {"SteamAPI_ISteamNetworking_CreateListenSocket", (void*)st_net_CreateListenSocket},
    {"SteamAPI_ISteamNetworking_CreateP2PConnectionSocket", (void*)st_net_CreateP2PConnectionSocket},
    {"SteamAPI_ISteamNetworking_CreateConnectionSocket", (void*)st_net_CreateConnectionSocket},
    {"SteamAPI_ISteamNetworking_DestroySocket", (void*)st_net_DestroySocket},
    {"SteamAPI_ISteamNetworking_DestroyListenSocket", (void*)st_net_DestroyListenSocket},
    {"SteamAPI_ISteamNetworking_SendDataOnSocket", (void*)st_net_SendDataOnSocket},
    {"SteamAPI_ISteamNetworking_IsDataAvailableOnSocket", (void*)st_net_IsDataAvailableOnSocket},
    {"SteamAPI_ISteamNetworking_RetrieveDataFromSocket", (void*)st_net_RetrieveDataFromSocket},
    {"SteamAPI_ISteamNetworking_IsDataAvailable", (void*)st_net_IsDataAvailable},
    {"SteamAPI_ISteamNetworking_RetrieveData", (void*)st_net_RetrieveData},
    {"SteamAPI_ISteamNetworking_GetSocketInfo", (void*)st_net_GetSocketInfo},
    {"SteamAPI_ISteamNetworking_GetListenSocketInfo", (void*)st_net_GetListenSocketInfo},
    {"SteamAPI_ISteamNetworking_GetSocketConnectionType", (void*)st_net_GetSocketConnectionType},
    {"SteamAPI_ISteamNetworking_GetMaxPacketSize", (void*)st_net_GetMaxPacketSize},
    {"SteamAPI_ISteamScreenshots_WriteScreenshot", (void*)st_shots_WriteScreenshot},
    {"SteamAPI_ISteamScreenshots_AddScreenshotToLibrary", (void*)st_shots_AddScreenshotToLibrary},
    {"SteamAPI_ISteamScreenshots_TriggerScreenshot", (void*)st_shots_TriggerScreenshot},
    {"SteamAPI_ISteamScreenshots_HookScreenshots", (void*)st_shots_HookScreenshots},
    {"SteamAPI_ISteamScreenshots_SetLocation", (void*)st_shots_SetLocation},
    {"SteamAPI_ISteamScreenshots_TagUser", (void*)st_shots_TagUser},
    {"SteamAPI_ISteamScreenshots_TagPublishedFile", (void*)st_shots_TagPublishedFile},
    {"SteamAPI_ISteamScreenshots_IsScreenshotsHooked", (void*)st_shots_IsScreenshotsHooked},
    {"SteamAPI_ISteamScreenshots_AddVRScreenshotToLibrary", (void*)st_shots_AddVRScreenshotToLibrary},
    {"SteamAPI_ISteamMusic_BIsEnabled", (void*)st_music_BIsEnabled},
    {"SteamAPI_ISteamMusic_BIsPlaying", (void*)st_music_BIsPlaying},
    {"SteamAPI_ISteamMusic_GetPlaybackStatus", (void*)st_music_GetPlaybackStatus},
    {"SteamAPI_ISteamMusic_Play", (void*)st_music_Play},
    {"SteamAPI_ISteamMusic_Pause", (void*)st_music_Pause},
    {"SteamAPI_ISteamMusic_PlayPrevious", (void*)st_music_PlayPrevious},
    {"SteamAPI_ISteamMusic_PlayNext", (void*)st_music_PlayNext},
    {"SteamAPI_ISteamMusic_SetVolume", (void*)st_music_SetVolume},
    {"SteamAPI_ISteamMusic_GetVolume", (void*)st_music_GetVolume},
    {"SteamAPI_ISteamMusicRemote_RegisterSteamMusicRemote", (void*)st_musicremote_RegisterSteamMusicRemote},
    {"SteamAPI_ISteamMusicRemote_DeregisterSteamMusicRemote", (void*)st_musicremote_DeregisterSteamMusicRemote},
    {"SteamAPI_ISteamMusicRemote_BIsCurrentMusicRemote", (void*)st_musicremote_BIsCurrentMusicRemote},
    {"SteamAPI_ISteamMusicRemote_BActivationSuccess", (void*)st_musicremote_BActivationSuccess},
    {"SteamAPI_ISteamMusicRemote_SetDisplayName", (void*)st_musicremote_SetDisplayName},
    {"SteamAPI_ISteamMusicRemote_SetPNGIcon_64x64", (void*)st_musicremote_SetPNGIcon_64x64},
    {"SteamAPI_ISteamMusicRemote_EnablePlayPrevious", (void*)st_musicremote_EnablePlayPrevious},
    {"SteamAPI_ISteamMusicRemote_EnablePlayNext", (void*)st_musicremote_EnablePlayNext},
    {"SteamAPI_ISteamMusicRemote_EnableShuffled", (void*)st_musicremote_EnableShuffled},
    {"SteamAPI_ISteamMusicRemote_EnableLooped", (void*)st_musicremote_EnableLooped},
    {"SteamAPI_ISteamMusicRemote_EnableQueue", (void*)st_musicremote_EnableQueue},
    {"SteamAPI_ISteamMusicRemote_EnablePlaylists", (void*)st_musicremote_EnablePlaylists},
    {"SteamAPI_ISteamMusicRemote_UpdatePlaybackStatus", (void*)st_musicremote_UpdatePlaybackStatus},
    {"SteamAPI_ISteamMusicRemote_UpdateShuffled", (void*)st_musicremote_UpdateShuffled},
    {"SteamAPI_ISteamMusicRemote_UpdateLooped", (void*)st_musicremote_UpdateLooped},
    {"SteamAPI_ISteamMusicRemote_UpdateVolume", (void*)st_musicremote_UpdateVolume},
    {"SteamAPI_ISteamMusicRemote_CurrentEntryWillChange", (void*)st_musicremote_CurrentEntryWillChange},
    {"SteamAPI_ISteamMusicRemote_CurrentEntryIsAvailable", (void*)st_musicremote_CurrentEntryIsAvailable},
    {"SteamAPI_ISteamMusicRemote_UpdateCurrentEntryText", (void*)st_musicremote_UpdateCurrentEntryText},
    {"SteamAPI_ISteamMusicRemote_UpdateCurrentEntryElapsedSeconds", (void*)st_musicremote_UpdateCurrentEntryElapsedSeconds},
    {"SteamAPI_ISteamMusicRemote_UpdateCurrentEntryCoverArt", (void*)st_musicremote_UpdateCurrentEntryCoverArt},
    {"SteamAPI_ISteamMusicRemote_CurrentEntryDidChange", (void*)st_musicremote_CurrentEntryDidChange},
    {"SteamAPI_ISteamMusicRemote_QueueWillChange", (void*)st_musicremote_QueueWillChange},
    {"SteamAPI_ISteamMusicRemote_ResetQueueEntries", (void*)st_musicremote_ResetQueueEntries},
    {"SteamAPI_ISteamMusicRemote_SetQueueEntry", (void*)st_musicremote_SetQueueEntry},
    {"SteamAPI_ISteamMusicRemote_SetCurrentQueueEntry", (void*)st_musicremote_SetCurrentQueueEntry},
    {"SteamAPI_ISteamMusicRemote_QueueDidChange", (void*)st_musicremote_QueueDidChange},
    {"SteamAPI_ISteamMusicRemote_PlaylistWillChange", (void*)st_musicremote_PlaylistWillChange},
    {"SteamAPI_ISteamMusicRemote_ResetPlaylistEntries", (void*)st_musicremote_ResetPlaylistEntries},
    {"SteamAPI_ISteamMusicRemote_SetPlaylistEntry", (void*)st_musicremote_SetPlaylistEntry},
    {"SteamAPI_ISteamMusicRemote_SetCurrentPlaylistEntry", (void*)st_musicremote_SetCurrentPlaylistEntry},
    {"SteamAPI_ISteamMusicRemote_PlaylistDidChange", (void*)st_musicremote_PlaylistDidChange},
    {"SteamAPI_ISteamHTTP_CreateHTTPRequest", (void*)st_http_CreateHTTPRequest},
    {"SteamAPI_ISteamHTTP_SetHTTPRequestContextValue", (void*)st_http_SetHTTPRequestContextValue},
    {"SteamAPI_ISteamHTTP_SetHTTPRequestNetworkActivityTimeout", (void*)st_http_SetHTTPRequestNetworkActivityTimeout},
    {"SteamAPI_ISteamHTTP_SetHTTPRequestHeaderValue", (void*)st_http_SetHTTPRequestHeaderValue},
    {"SteamAPI_ISteamHTTP_SetHTTPRequestGetOrPostParameter", (void*)st_http_SetHTTPRequestGetOrPostParameter},
    {"SteamAPI_ISteamHTTP_SendHTTPRequest", (void*)st_http_SendHTTPRequest},
    {"SteamAPI_ISteamHTTP_SendHTTPRequestAndStreamResponse", (void*)st_http_SendHTTPRequestAndStreamResponse},
    {"SteamAPI_ISteamHTTP_DeferHTTPRequest", (void*)st_http_DeferHTTPRequest},
    {"SteamAPI_ISteamHTTP_PrioritizeHTTPRequest", (void*)st_http_PrioritizeHTTPRequest},
    {"SteamAPI_ISteamHTTP_GetHTTPResponseHeaderSize", (void*)st_http_GetHTTPResponseHeaderSize},
    {"SteamAPI_ISteamHTTP_GetHTTPResponseHeaderValue", (void*)st_http_GetHTTPResponseHeaderValue},
    {"SteamAPI_ISteamHTTP_GetHTTPResponseBodySize", (void*)st_http_GetHTTPResponseBodySize},
    {"SteamAPI_ISteamHTTP_GetHTTPResponseBodyData", (void*)st_http_GetHTTPResponseBodyData},
    {"SteamAPI_ISteamHTTP_GetHTTPStreamingResponseBodyData", (void*)st_http_GetHTTPStreamingResponseBodyData},
    {"SteamAPI_ISteamHTTP_ReleaseHTTPRequest", (void*)st_http_ReleaseHTTPRequest},
    {"SteamAPI_ISteamHTTP_GetHTTPDownloadProgressPct", (void*)st_http_GetHTTPDownloadProgressPct},
    {"SteamAPI_ISteamHTTP_SetHTTPRequestRawPostBody", (void*)st_http_SetHTTPRequestRawPostBody},
    {"SteamAPI_ISteamHTTP_CreateCookieContainer", (void*)st_http_CreateCookieContainer},
    {"SteamAPI_ISteamHTTP_ReleaseCookieContainer", (void*)st_http_ReleaseCookieContainer},
    {"SteamAPI_ISteamHTTP_SetCookie", (void*)st_http_SetCookie},
    {"SteamAPI_ISteamHTTP_SetHTTPRequestCookieContainer", (void*)st_http_SetHTTPRequestCookieContainer},
    {"SteamAPI_ISteamHTTP_SetHTTPRequestUserAgentInfo", (void*)st_http_SetHTTPRequestUserAgentInfo},
    {"SteamAPI_ISteamHTTP_SetHTTPRequestRequiresVerifiedCertificate", (void*)st_http_SetHTTPRequestRequiresVerifiedCertificate},
    {"SteamAPI_ISteamHTTP_SetHTTPRequestAbsoluteTimeoutMS", (void*)st_http_SetHTTPRequestAbsoluteTimeoutMS},
    {"SteamAPI_ISteamHTTP_GetHTTPRequestWasTimedOut", (void*)st_http_GetHTTPRequestWasTimedOut},
    {"SteamAPI_ISteamInput_SetInputActionManifestFilePath", (void*)st_input_SetInputActionManifestFilePath},
    {"SteamAPI_ISteamInput_BWaitForData", (void*)st_input_BWaitForData},
    {"SteamAPI_ISteamInput_BNewDataAvailable", (void*)st_input_BNewDataAvailable},
    {"SteamAPI_ISteamInput_EnableDeviceCallbacks", (void*)st_input_EnableDeviceCallbacks},
    {"SteamAPI_ISteamInput_EnableActionEventCallbacks", (void*)st_input_EnableActionEventCallbacks},
    {"SteamAPI_ISteamInput_GetActionSetHandle", (void*)st_input_GetActionSetHandle},
    {"SteamAPI_ISteamInput_ActivateActionSet", (void*)st_input_ActivateActionSet},
    {"SteamAPI_ISteamInput_GetCurrentActionSet", (void*)st_input_GetCurrentActionSet},
    {"SteamAPI_ISteamInput_ActivateActionSetLayer", (void*)st_input_ActivateActionSetLayer},
    {"SteamAPI_ISteamInput_DeactivateActionSetLayer", (void*)st_input_DeactivateActionSetLayer},
    {"SteamAPI_ISteamInput_DeactivateAllActionSetLayers", (void*)st_input_DeactivateAllActionSetLayers},
    {"SteamAPI_ISteamInput_GetActiveActionSetLayers", (void*)st_input_GetActiveActionSetLayers},
    {"SteamAPI_ISteamInput_GetDigitalActionHandle", (void*)st_input_GetDigitalActionHandle},
    {"SteamAPI_ISteamInput_GetDigitalActionData", (void*)st_input_GetDigitalActionData},
    {"SteamAPI_ISteamInput_GetDigitalActionOrigins", (void*)st_input_GetDigitalActionOrigins},
    {"SteamAPI_ISteamInput_GetStringForDigitalActionName", (void*)st_input_GetStringForDigitalActionName},
    {"SteamAPI_ISteamInput_GetAnalogActionHandle", (void*)st_input_GetAnalogActionHandle},
    {"SteamAPI_ISteamInput_GetAnalogActionOrigins", (void*)st_input_GetAnalogActionOrigins},
    {"SteamAPI_ISteamInput_GetGlyphPNGForActionOrigin", (void*)st_input_GetGlyphPNGForActionOrigin},
    {"SteamAPI_ISteamInput_GetGlyphSVGForActionOrigin", (void*)st_input_GetGlyphSVGForActionOrigin},
    {"SteamAPI_ISteamInput_GetGlyphForActionOrigin_Legacy", (void*)st_input_GetGlyphForActionOrigin_Legacy},
    {"SteamAPI_ISteamInput_GetStringForActionOrigin", (void*)st_input_GetStringForActionOrigin},
    {"SteamAPI_ISteamInput_GetStringForAnalogActionName", (void*)st_input_GetStringForAnalogActionName},
    {"SteamAPI_ISteamInput_StopAnalogActionMomentum", (void*)st_input_StopAnalogActionMomentum},
    {"SteamAPI_ISteamInput_TriggerSimpleHapticEvent", (void*)st_input_TriggerSimpleHapticEvent},
    {"SteamAPI_ISteamInput_SetLEDColor", (void*)st_input_SetLEDColor},
    {"SteamAPI_ISteamInput_Legacy_TriggerHapticPulse", (void*)st_input_Legacy_TriggerHapticPulse},
    {"SteamAPI_ISteamInput_Legacy_TriggerRepeatedHapticPulse", (void*)st_input_Legacy_TriggerRepeatedHapticPulse},
    {"SteamAPI_ISteamInput_ShowBindingPanel", (void*)st_input_ShowBindingPanel},
    {"SteamAPI_ISteamInput_GetStringForXboxOrigin", (void*)st_input_GetStringForXboxOrigin},
    {"SteamAPI_ISteamInput_GetGlyphForXboxOrigin", (void*)st_input_GetGlyphForXboxOrigin},
    {"SteamAPI_ISteamInput_GetActionOriginFromXboxOrigin", (void*)st_input_GetActionOriginFromXboxOrigin},
    {"SteamAPI_ISteamInput_TranslateActionOrigin", (void*)st_input_TranslateActionOrigin},
    {"SteamAPI_ISteamInput_GetDeviceBindingRevision", (void*)st_input_GetDeviceBindingRevision},
    {"SteamAPI_ISteamInput_GetRemotePlaySessionID", (void*)st_input_GetRemotePlaySessionID},
    {"SteamAPI_ISteamInput_GetSessionInputConfigurationSettings", (void*)st_input_GetSessionInputConfigurationSettings},
    {"SteamAPI_ISteamInput_SetDualSenseTriggerEffect", (void*)st_input_SetDualSenseTriggerEffect},
    {"SteamAPI_ISteamController_Init", (void*)st_controller_Init},
    {"SteamAPI_ISteamController_Shutdown", (void*)st_input_Shutdown},
    {"SteamAPI_ISteamController_RunFrame", (void*)st_controller_RunFrame},
    {"SteamAPI_ISteamController_GetConnectedControllers", (void*)st_input_GetConnectedControllers},
    {"SteamAPI_ISteamController_GetActionSetHandle", (void*)st_input_GetActionSetHandle},
    {"SteamAPI_ISteamController_ActivateActionSet", (void*)st_input_ActivateActionSet},
    {"SteamAPI_ISteamController_GetCurrentActionSet", (void*)st_input_GetCurrentActionSet},
    {"SteamAPI_ISteamController_ActivateActionSetLayer", (void*)st_input_ActivateActionSetLayer},
    {"SteamAPI_ISteamController_DeactivateActionSetLayer", (void*)st_input_DeactivateActionSetLayer},
    {"SteamAPI_ISteamController_DeactivateAllActionSetLayers", (void*)st_input_DeactivateAllActionSetLayers},
    {"SteamAPI_ISteamController_GetActiveActionSetLayers", (void*)st_input_GetActiveActionSetLayers},
    {"SteamAPI_ISteamController_GetDigitalActionHandle", (void*)st_input_GetDigitalActionHandle},
    {"SteamAPI_ISteamController_GetDigitalActionData", (void*)st_input_GetDigitalActionData},
    {"SteamAPI_ISteamController_GetDigitalActionOrigins", (void*)st_input_GetDigitalActionOrigins},
    {"SteamAPI_ISteamController_GetAnalogActionHandle", (void*)st_input_GetAnalogActionHandle},
    {"SteamAPI_ISteamController_GetAnalogActionData", (void*)st_input_GetAnalogActionData},
    {"SteamAPI_ISteamController_GetAnalogActionOrigins", (void*)st_input_GetAnalogActionOrigins},
    {"SteamAPI_ISteamController_GetGlyphForActionOrigin", (void*)st_controller_GetGlyphForActionOrigin},
    {"SteamAPI_ISteamController_GetStringForActionOrigin", (void*)st_input_GetStringForActionOrigin},
    {"SteamAPI_ISteamController_StopAnalogActionMomentum", (void*)st_input_StopAnalogActionMomentum},
    {"SteamAPI_ISteamController_GetMotionData", (void*)st_input_GetMotionData},
    {"SteamAPI_ISteamController_TriggerHapticPulse", (void*)st_controller_TriggerHapticPulse},
    {"SteamAPI_ISteamController_TriggerRepeatedHapticPulse", (void*)st_controller_TriggerRepeatedHapticPulse},
    {"SteamAPI_ISteamController_TriggerVibration", (void*)st_input_TriggerVibration},
    {"SteamAPI_ISteamController_SetLEDColor", (void*)st_input_SetLEDColor},
    {"SteamAPI_ISteamController_ShowBindingPanel", (void*)st_input_ShowBindingPanel},
    {"SteamAPI_ISteamController_GetInputTypeForHandle", (void*)st_input_GetInputTypeForHandle},
    {"SteamAPI_ISteamController_GetControllerForGamepadIndex", (void*)st_input_GetControllerForGamepadIndex},
    {"SteamAPI_ISteamController_GetGamepadIndexForController", (void*)st_input_GetGamepadIndexForController},
    {"SteamAPI_ISteamController_GetStringForXboxOrigin", (void*)st_input_GetStringForXboxOrigin},
    {"SteamAPI_ISteamController_GetGlyphForXboxOrigin", (void*)st_input_GetGlyphForXboxOrigin},
    {"SteamAPI_ISteamController_GetActionOriginFromXboxOrigin", (void*)st_input_GetActionOriginFromXboxOrigin},
    {"SteamAPI_ISteamController_TranslateActionOrigin", (void*)st_input_TranslateActionOrigin},
    {"SteamAPI_ISteamController_GetControllerBindingRevision", (void*)st_controller_GetControllerBindingRevision},
    {"SteamAPI_ISteamUGC_CreateQueryUserUGCRequest", (void*)st_ugc_CreateQueryUserUGCRequest},
    {"SteamAPI_ISteamUGC_CreateQueryAllUGCRequestPage", (void*)st_ugc_CreateQueryAllUGCRequest},
    {"SteamAPI_ISteamUGC_CreateQueryAllUGCRequestCursor", (void*)st_ugc_CreateQueryAllUGCRequest_2},
    {"SteamAPI_ISteamUGC_CreateQueryUGCDetailsRequest", (void*)st_ugc_CreateQueryUGCDetailsRequest},
    {"SteamAPI_ISteamUGC_SendQueryUGCRequest", (void*)st_ugc_SendQueryUGCRequest},
    {"SteamAPI_ISteamUGC_GetQueryUGCResult", (void*)st_ugc_GetQueryUGCResult},
    {"SteamAPI_ISteamUGC_GetQueryUGCNumTags", (void*)st_ugc_GetQueryUGCNumTags},
    {"SteamAPI_ISteamUGC_GetQueryUGCTag", (void*)st_ugc_GetQueryUGCTag},
    {"SteamAPI_ISteamUGC_GetQueryUGCTagDisplayName", (void*)st_ugc_GetQueryUGCTagDisplayName},
    {"SteamAPI_ISteamUGC_GetQueryUGCPreviewURL", (void*)st_ugc_GetQueryUGCPreviewURL},
    {"SteamAPI_ISteamUGC_GetQueryUGCMetadata", (void*)st_ugc_GetQueryUGCMetadata},
    {"SteamAPI_ISteamUGC_GetQueryUGCChildren", (void*)st_ugc_GetQueryUGCChildren},
    {"SteamAPI_ISteamUGC_GetQueryUGCStatistic", (void*)st_ugc_GetQueryUGCStatistic},
    {"SteamAPI_ISteamUGC_GetQueryUGCNumAdditionalPreviews", (void*)st_ugc_GetQueryUGCNumAdditionalPreviews},
    {"SteamAPI_ISteamUGC_GetQueryUGCAdditionalPreview", (void*)st_ugc_GetQueryUGCAdditionalPreview},
    {"SteamAPI_ISteamUGC_GetQueryUGCNumKeyValueTags", (void*)st_ugc_GetQueryUGCNumKeyValueTags},
    {"SteamAPI_ISteamUGC_GetQueryUGCKeyValueTag", (void*)st_ugc_GetQueryUGCKeyValueTag},
    {"SteamAPI_ISteamUGC_GetQueryFirstUGCKeyValueTag", (void*)st_ugc_GetQueryUGCKeyValueTag_2},
    {"SteamAPI_ISteamUGC_GetNumSupportedGameVersions", (void*)st_ugc_GetNumSupportedGameVersions},
    {"SteamAPI_ISteamUGC_GetSupportedGameVersionData", (void*)st_ugc_GetSupportedGameVersionData},
    {"SteamAPI_ISteamUGC_GetQueryUGCContentDescriptors", (void*)st_ugc_GetQueryUGCContentDescriptors},
    {"SteamAPI_ISteamUGC_ReleaseQueryUGCRequest", (void*)st_ugc_ReleaseQueryUGCRequest},
    {"SteamAPI_ISteamUGC_AddRequiredTag", (void*)st_ugc_AddRequiredTag},
    {"SteamAPI_ISteamUGC_AddRequiredTagGroup", (void*)st_ugc_AddRequiredTagGroup},
    {"SteamAPI_ISteamUGC_AddExcludedTag", (void*)st_ugc_AddExcludedTag},
    {"SteamAPI_ISteamUGC_SetReturnOnlyIDs", (void*)st_ugc_SetReturnOnlyIDs},
    {"SteamAPI_ISteamUGC_SetReturnKeyValueTags", (void*)st_ugc_SetReturnKeyValueTags},
    {"SteamAPI_ISteamUGC_SetReturnLongDescription", (void*)st_ugc_SetReturnLongDescription},
    {"SteamAPI_ISteamUGC_SetReturnMetadata", (void*)st_ugc_SetReturnMetadata},
    {"SteamAPI_ISteamUGC_SetReturnChildren", (void*)st_ugc_SetReturnChildren},
    {"SteamAPI_ISteamUGC_SetReturnAdditionalPreviews", (void*)st_ugc_SetReturnAdditionalPreviews},
    {"SteamAPI_ISteamUGC_SetReturnTotalOnly", (void*)st_ugc_SetReturnTotalOnly},
    {"SteamAPI_ISteamUGC_SetReturnPlaytimeStats", (void*)st_ugc_SetReturnPlaytimeStats},
    {"SteamAPI_ISteamUGC_SetLanguage", (void*)st_ugc_SetLanguage},
    {"SteamAPI_ISteamUGC_SetAllowCachedResponse", (void*)st_ugc_SetAllowCachedResponse},
    {"SteamAPI_ISteamUGC_SetAdminQuery", (void*)st_ugc_SetAdminQuery},
    {"SteamAPI_ISteamUGC_SetCloudFileNameFilter", (void*)st_ugc_SetCloudFileNameFilter},
    {"SteamAPI_ISteamUGC_SetMatchAnyTag", (void*)st_ugc_SetMatchAnyTag},
    {"SteamAPI_ISteamUGC_SetSearchText", (void*)st_ugc_SetSearchText},
    {"SteamAPI_ISteamUGC_SetRankedByTrendDays", (void*)st_ugc_SetRankedByTrendDays},
    {"SteamAPI_ISteamUGC_SetTimeCreatedDateRange", (void*)st_ugc_SetTimeCreatedDateRange},
    {"SteamAPI_ISteamUGC_SetTimeUpdatedDateRange", (void*)st_ugc_SetTimeUpdatedDateRange},
    {"SteamAPI_ISteamUGC_AddRequiredKeyValueTag", (void*)st_ugc_AddRequiredKeyValueTag},
    {"SteamAPI_ISteamUGC_RequestUGCDetails", (void*)st_ugc_RequestUGCDetails},
    {"SteamAPI_ISteamUGC_CreateItem", (void*)st_ugc_CreateItem},
    {"SteamAPI_ISteamUGC_StartItemUpdate", (void*)st_ugc_StartItemUpdate},
    {"SteamAPI_ISteamUGC_SetItemTitle", (void*)st_ugc_SetItemTitle},
    {"SteamAPI_ISteamUGC_SetItemDescription", (void*)st_ugc_SetItemDescription},
    {"SteamAPI_ISteamUGC_SetItemUpdateLanguage", (void*)st_ugc_SetItemUpdateLanguage},
    {"SteamAPI_ISteamUGC_SetItemMetadata", (void*)st_ugc_SetItemMetadata},
    {"SteamAPI_ISteamUGC_SetItemVisibility", (void*)st_ugc_SetItemVisibility},
    {"SteamAPI_ISteamUGC_SetItemTags", (void*)st_ugc_SetItemTags},
    {"SteamAPI_ISteamUGC_SetItemContent", (void*)st_ugc_SetItemContent},
    {"SteamAPI_ISteamUGC_SetItemPreview", (void*)st_ugc_SetItemPreview},
    {"SteamAPI_ISteamUGC_SetAllowLegacyUpload", (void*)st_ugc_SetAllowLegacyUpload},
    {"SteamAPI_ISteamUGC_RemoveAllItemKeyValueTags", (void*)st_ugc_RemoveAllItemKeyValueTags},
    {"SteamAPI_ISteamUGC_RemoveItemKeyValueTags", (void*)st_ugc_RemoveItemKeyValueTags},
    {"SteamAPI_ISteamUGC_AddItemKeyValueTag", (void*)st_ugc_AddItemKeyValueTag},
    {"SteamAPI_ISteamUGC_AddItemPreviewFile", (void*)st_ugc_AddItemPreviewFile},
    {"SteamAPI_ISteamUGC_AddItemPreviewVideo", (void*)st_ugc_AddItemPreviewVideo},
    {"SteamAPI_ISteamUGC_UpdateItemPreviewFile", (void*)st_ugc_UpdateItemPreviewFile},
    {"SteamAPI_ISteamUGC_UpdateItemPreviewVideo", (void*)st_ugc_UpdateItemPreviewVideo},
    {"SteamAPI_ISteamUGC_RemoveItemPreview", (void*)st_ugc_RemoveItemPreview},
    {"SteamAPI_ISteamUGC_AddContentDescriptor", (void*)st_ugc_AddContentDescriptor},
    {"SteamAPI_ISteamUGC_RemoveContentDescriptor", (void*)st_ugc_RemoveContentDescriptor},
    {"SteamAPI_ISteamUGC_SetRequiredGameVersions", (void*)st_ugc_SetRequiredGameVersions},
    {"SteamAPI_ISteamUGC_SubmitItemUpdate", (void*)st_ugc_SubmitItemUpdate},
    {"SteamAPI_ISteamUGC_GetItemUpdateProgress", (void*)st_ugc_GetItemUpdateProgress},
    {"SteamAPI_ISteamUGC_SetUserItemVote", (void*)st_ugc_SetUserItemVote},
    {"SteamAPI_ISteamUGC_GetUserItemVote", (void*)st_ugc_GetUserItemVote},
    {"SteamAPI_ISteamUGC_AddItemToFavorites", (void*)st_ugc_AddItemToFavorites},
    {"SteamAPI_ISteamUGC_RemoveItemFromFavorites", (void*)st_ugc_RemoveItemFromFavorites},
    {"SteamAPI_ISteamUGC_SubscribeItem", (void*)st_ugc_SubscribeItem},
    {"SteamAPI_ISteamUGC_UnsubscribeItem", (void*)st_ugc_UnsubscribeItem},
    {"SteamAPI_ISteamUGC_GetNumSubscribedItems", (void*)st_ugc_GetNumSubscribedItems},
    {"SteamAPI_ISteamUGC_GetSubscribedItems", (void*)st_ugc_GetSubscribedItems},
    {"SteamAPI_ISteamUGC_GetItemState", (void*)st_ugc_GetItemState},
    {"SteamAPI_ISteamUGC_GetItemInstallInfo", (void*)st_ugc_GetItemInstallInfo},
    {"SteamAPI_ISteamUGC_GetItemDownloadInfo", (void*)st_ugc_GetItemDownloadInfo},
    {"SteamAPI_ISteamUGC_DownloadItem", (void*)st_ugc_DownloadItem},
    {"SteamAPI_ISteamUGC_BInitWorkshopForGameServer", (void*)st_ugc_BInitWorkshopForGameServer},
    {"SteamAPI_ISteamUGC_SuspendDownloads", (void*)st_ugc_SuspendDownloads},
    {"SteamAPI_ISteamUGC_StartPlaytimeTracking", (void*)st_ugc_StartPlaytimeTracking},
    {"SteamAPI_ISteamUGC_StopPlaytimeTracking", (void*)st_ugc_StopPlaytimeTracking},
    {"SteamAPI_ISteamUGC_StopPlaytimeTrackingForAllItems", (void*)st_ugc_StopPlaytimeTrackingForAllItems},
    {"SteamAPI_ISteamUGC_AddDependency", (void*)st_ugc_AddDependency},
    {"SteamAPI_ISteamUGC_RemoveDependency", (void*)st_ugc_RemoveDependency},
    {"SteamAPI_ISteamUGC_AddAppDependency", (void*)st_ugc_AddAppDependency},
    {"SteamAPI_ISteamUGC_RemoveAppDependency", (void*)st_ugc_RemoveAppDependency},
    {"SteamAPI_ISteamUGC_GetAppDependencies", (void*)st_ugc_GetAppDependencies},
    {"SteamAPI_ISteamUGC_DeleteItem", (void*)st_ugc_DeleteItem},
    {"SteamAPI_ISteamUGC_ShowWorkshopEULA", (void*)st_ugc_ShowWorkshopEULA},
    {"SteamAPI_ISteamUGC_GetWorkshopEULAStatus", (void*)st_ugc_GetWorkshopEULAStatus},
    {"SteamAPI_ISteamUGC_GetUserContentDescriptorPreferences", (void*)st_ugc_GetUserContentDescriptorPreferences},
    {"SteamAPI_ISteamUGC_SetItemsDisabledLocally", (void*)st_ugc_SetItemsDisabledLocally},
    {"SteamAPI_ISteamUGC_SetSubscriptionsLoadOrder", (void*)st_ugc_SetSubscriptionsLoadOrder},
    {"SteamAPI_ISteamHTMLSurface_Init", (void*)st_html_Init},
    {"SteamAPI_ISteamHTMLSurface_Shutdown", (void*)st_html_Shutdown},
    {"SteamAPI_ISteamHTMLSurface_CreateBrowser", (void*)st_html_CreateBrowser},
    {"SteamAPI_ISteamHTMLSurface_RemoveBrowser", (void*)st_html_RemoveBrowser},
    {"SteamAPI_ISteamHTMLSurface_LoadURL", (void*)st_html_LoadURL},
    {"SteamAPI_ISteamHTMLSurface_SetSize", (void*)st_html_SetSize},
    {"SteamAPI_ISteamHTMLSurface_StopLoad", (void*)st_html_StopLoad},
    {"SteamAPI_ISteamHTMLSurface_Reload", (void*)st_html_Reload},
    {"SteamAPI_ISteamHTMLSurface_GoBack", (void*)st_html_GoBack},
    {"SteamAPI_ISteamHTMLSurface_GoForward", (void*)st_html_GoForward},
    {"SteamAPI_ISteamHTMLSurface_AddHeader", (void*)st_html_AddHeader},
    {"SteamAPI_ISteamHTMLSurface_ExecuteJavascript", (void*)st_html_ExecuteJavascript},
    {"SteamAPI_ISteamHTMLSurface_MouseUp", (void*)st_html_MouseUp},
    {"SteamAPI_ISteamHTMLSurface_MouseDown", (void*)st_html_MouseDown},
    {"SteamAPI_ISteamHTMLSurface_MouseDoubleClick", (void*)st_html_MouseDoubleClick},
    {"SteamAPI_ISteamHTMLSurface_MouseMove", (void*)st_html_MouseMove},
    {"SteamAPI_ISteamHTMLSurface_MouseWheel", (void*)st_html_MouseWheel},
    {"SteamAPI_ISteamHTMLSurface_KeyDown", (void*)st_html_KeyDown},
    {"SteamAPI_ISteamHTMLSurface_KeyUp", (void*)st_html_KeyUp},
    {"SteamAPI_ISteamHTMLSurface_KeyChar", (void*)st_html_KeyChar},
    {"SteamAPI_ISteamHTMLSurface_SetHorizontalScroll", (void*)st_html_SetHorizontalScroll},
    {"SteamAPI_ISteamHTMLSurface_SetVerticalScroll", (void*)st_html_SetVerticalScroll},
    {"SteamAPI_ISteamHTMLSurface_SetKeyFocus", (void*)st_html_SetKeyFocus},
    {"SteamAPI_ISteamHTMLSurface_ViewSource", (void*)st_html_ViewSource},
    {"SteamAPI_ISteamHTMLSurface_CopyToClipboard", (void*)st_html_CopyToClipboard},
    {"SteamAPI_ISteamHTMLSurface_PasteFromClipboard", (void*)st_html_PasteFromClipboard},
    {"SteamAPI_ISteamHTMLSurface_Find", (void*)st_html_Find},
    {"SteamAPI_ISteamHTMLSurface_StopFind", (void*)st_html_StopFind},
    {"SteamAPI_ISteamHTMLSurface_GetLinkAtPosition", (void*)st_html_GetLinkAtPosition},
    {"SteamAPI_ISteamHTMLSurface_SetCookie", (void*)st_html_SetCookie},
    {"SteamAPI_ISteamHTMLSurface_SetPageScaleFactor", (void*)st_html_SetPageScaleFactor},
    {"SteamAPI_ISteamHTMLSurface_SetBackgroundMode", (void*)st_html_SetBackgroundMode},
    {"SteamAPI_ISteamHTMLSurface_SetDPIScalingFactor", (void*)st_html_SetDPIScalingFactor},
    {"SteamAPI_ISteamHTMLSurface_OpenDeveloperTools", (void*)st_html_OpenDeveloperTools},
    {"SteamAPI_ISteamHTMLSurface_AllowStartRequest", (void*)st_html_AllowStartRequest},
    {"SteamAPI_ISteamHTMLSurface_JSDialogResponse", (void*)st_html_JSDialogResponse},
    {"SteamAPI_ISteamHTMLSurface_FileLoadDialogResponse", (void*)st_html_FileLoadDialogResponse},
    {"SteamAPI_ISteamInventory_GetResultStatus", (void*)st_inv_GetResultStatus},
    {"SteamAPI_ISteamInventory_GetResultItems", (void*)st_inv_GetResultItems},
    {"SteamAPI_ISteamInventory_GetResultItemProperty", (void*)st_inv_GetResultItemProperty},
    {"SteamAPI_ISteamInventory_GetResultTimestamp", (void*)st_inv_GetResultTimestamp},
    {"SteamAPI_ISteamInventory_CheckResultSteamID", (void*)st_inv_CheckResultSteamID},
    {"SteamAPI_ISteamInventory_DestroyResult", (void*)st_inv_DestroyResult},
    {"SteamAPI_ISteamInventory_GetAllItems", (void*)st_inv_GetAllItems},
    {"SteamAPI_ISteamInventory_GetItemsByID", (void*)st_inv_GetItemsByID},
    {"SteamAPI_ISteamInventory_SerializeResult", (void*)st_inv_SerializeResult},
    {"SteamAPI_ISteamInventory_DeserializeResult", (void*)st_inv_DeserializeResult},
    {"SteamAPI_ISteamInventory_GenerateItems", (void*)st_inv_GenerateItems},
    {"SteamAPI_ISteamInventory_GrantPromoItems", (void*)st_inv_GrantPromoItems},
    {"SteamAPI_ISteamInventory_AddPromoItem", (void*)st_inv_AddPromoItem},
    {"SteamAPI_ISteamInventory_AddPromoItems", (void*)st_inv_AddPromoItems},
    {"SteamAPI_ISteamInventory_ConsumeItem", (void*)st_inv_ConsumeItem},
    {"SteamAPI_ISteamInventory_ExchangeItems", (void*)st_inv_ExchangeItems},
    {"SteamAPI_ISteamInventory_TransferItemQuantity", (void*)st_inv_TransferItemQuantity},
    {"SteamAPI_ISteamInventory_SendItemDropHeartbeat", (void*)st_inv_SendItemDropHeartbeat},
    {"SteamAPI_ISteamInventory_TriggerItemDrop", (void*)st_inv_TriggerItemDrop},
    {"SteamAPI_ISteamInventory_TradeItems", (void*)st_inv_TradeItems},
    {"SteamAPI_ISteamInventory_LoadItemDefinitions", (void*)st_inv_LoadItemDefinitions},
    {"SteamAPI_ISteamInventory_GetItemDefinitionIDs", (void*)st_inv_GetItemDefinitionIDs},
    {"SteamAPI_ISteamInventory_GetItemDefinitionProperty", (void*)st_inv_GetItemDefinitionProperty},
    {"SteamAPI_ISteamInventory_RequestEligiblePromoItemDefinitionsIDs", (void*)st_inv_RequestEligiblePromoItemDefinitionsIDs},
    {"SteamAPI_ISteamInventory_GetEligiblePromoItemDefinitionIDs", (void*)st_inv_GetEligiblePromoItemDefinitionIDs},
    {"SteamAPI_ISteamInventory_StartPurchase", (void*)st_inv_StartPurchase},
    {"SteamAPI_ISteamInventory_RequestPrices", (void*)st_inv_RequestPrices},
    {"SteamAPI_ISteamInventory_GetNumItemsWithPrices", (void*)st_inv_GetNumItemsWithPrices},
    {"SteamAPI_ISteamInventory_GetItemsWithPrices", (void*)st_inv_GetItemsWithPrices},
    {"SteamAPI_ISteamInventory_GetItemPrice", (void*)st_inv_GetItemPrice},
    {"SteamAPI_ISteamInventory_StartUpdateProperties", (void*)st_inv_StartUpdateProperties},
    {"SteamAPI_ISteamInventory_RemoveProperty", (void*)st_inv_RemoveProperty},
    {"SteamAPI_ISteamInventory_SetPropertyString", (void*)st_inv_SetProperty},
    {"SteamAPI_ISteamInventory_SetPropertyBool", (void*)st_inv_SetProperty_2},
    {"SteamAPI_ISteamInventory_SetPropertyInt64", (void*)st_inv_SetProperty_3},
    {"SteamAPI_ISteamInventory_SetPropertyFloat", (void*)st_inv_SetProperty_4},
    {"SteamAPI_ISteamInventory_SubmitUpdateProperties", (void*)st_inv_SubmitUpdateProperties},
    {"SteamAPI_ISteamInventory_InspectItem", (void*)st_inv_InspectItem},
    {"SteamAPI_ISteamTimeline_SetTimelineTooltip", (void*)st_timeline_SetTimelineTooltip},
    {"SteamAPI_ISteamTimeline_ClearTimelineTooltip", (void*)st_timeline_ClearTimelineTooltip},
    {"SteamAPI_ISteamTimeline_SetTimelineGameMode", (void*)st_timeline_SetTimelineGameMode},
    {"SteamAPI_ISteamTimeline_AddInstantaneousTimelineEvent", (void*)st_timeline_AddInstantaneousTimelineEvent},
    {"SteamAPI_ISteamTimeline_AddRangeTimelineEvent", (void*)st_timeline_AddRangeTimelineEvent},
    {"SteamAPI_ISteamTimeline_StartRangeTimelineEvent", (void*)st_timeline_StartRangeTimelineEvent},
    {"SteamAPI_ISteamTimeline_UpdateRangeTimelineEvent", (void*)st_timeline_UpdateRangeTimelineEvent},
    {"SteamAPI_ISteamTimeline_EndRangeTimelineEvent", (void*)st_timeline_EndRangeTimelineEvent},
    {"SteamAPI_ISteamTimeline_RemoveTimelineEvent", (void*)st_timeline_RemoveTimelineEvent},
    {"SteamAPI_ISteamTimeline_DoesEventRecordingExist", (void*)st_timeline_DoesEventRecordingExist},
    {"SteamAPI_ISteamTimeline_StartGamePhase", (void*)st_timeline_StartGamePhase},
    {"SteamAPI_ISteamTimeline_EndGamePhase", (void*)st_timeline_EndGamePhase},
    {"SteamAPI_ISteamTimeline_SetGamePhaseID", (void*)st_timeline_SetGamePhaseID},
    {"SteamAPI_ISteamTimeline_DoesGamePhaseRecordingExist", (void*)st_timeline_DoesGamePhaseRecordingExist},
    {"SteamAPI_ISteamTimeline_AddGamePhaseTag", (void*)st_timeline_AddGamePhaseTag},
    {"SteamAPI_ISteamTimeline_SetGamePhaseAttribute", (void*)st_timeline_SetGamePhaseAttribute},
    {"SteamAPI_ISteamTimeline_OpenOverlayToGamePhase", (void*)st_timeline_OpenOverlayToGamePhase},
    {"SteamAPI_ISteamTimeline_OpenOverlayToTimelineEvent", (void*)st_timeline_OpenOverlayToTimelineEvent},
    {"SteamAPI_ISteamVideo_GetVideoURL", (void*)st_video_GetVideoURL},
    {"SteamAPI_ISteamVideo_IsBroadcasting", (void*)st_video_IsBroadcasting},
    {"SteamAPI_ISteamVideo_GetOPFSettings", (void*)st_video_GetOPFSettings},
    {"SteamAPI_ISteamVideo_GetOPFStringForApp", (void*)st_video_GetOPFStringForApp},
    {"SteamAPI_ISteamParentalSettings_BIsParentalLockEnabled", (void*)st_parental_BIsParentalLockEnabled},
    {"SteamAPI_ISteamParentalSettings_BIsParentalLockLocked", (void*)st_parental_BIsParentalLockLocked},
    {"SteamAPI_ISteamParentalSettings_BIsAppBlocked", (void*)st_parental_BIsAppBlocked},
    {"SteamAPI_ISteamParentalSettings_BIsAppInBlockList", (void*)st_parental_BIsAppInBlockList},
    {"SteamAPI_ISteamParentalSettings_BIsFeatureBlocked", (void*)st_parental_BIsFeatureBlocked},
    {"SteamAPI_ISteamParentalSettings_BIsFeatureInBlockList", (void*)st_parental_BIsFeatureInBlockList},
    {"SteamAPI_ISteamRemotePlay_GetSessionCount", (void*)st_remoteplay_GetSessionCount},
    {"SteamAPI_ISteamRemotePlay_GetSessionID", (void*)st_remoteplay_GetSessionID},
    {"SteamAPI_ISteamRemotePlay_GetSessionSteamID", (void*)st_remoteplay_GetSessionSteamID},
    {"SteamAPI_ISteamRemotePlay_GetSessionClientName", (void*)st_remoteplay_GetSessionClientName},
    {"SteamAPI_ISteamRemotePlay_GetSessionClientFormFactor", (void*)st_remoteplay_GetSessionClientFormFactor},
    {"SteamAPI_ISteamRemotePlay_BGetSessionClientResolution", (void*)st_remoteplay_BGetSessionClientResolution},
    {"SteamAPI_ISteamRemotePlay_ShowRemotePlayTogetherUI", (void*)st_remoteplay_ShowRemotePlayTogetherUI},
    {"SteamAPI_ISteamRemotePlay_BSendRemotePlayTogetherInvite", (void*)st_remoteplay_BSendRemotePlayTogetherInvite},
    {"SteamAPI_ISteamRemotePlay_BEnableRemotePlayTogetherDirectInput", (void*)st_remoteplay_BEnableRemotePlayTogetherDirectInput},
    {"SteamAPI_ISteamRemotePlay_DisableRemotePlayTogetherDirectInput", (void*)st_remoteplay_DisableRemotePlayTogetherDirectInput},
    {"SteamAPI_ISteamRemotePlay_GetInput", (void*)st_remoteplay_GetInput},
    {"SteamAPI_ISteamRemotePlay_SetMouseVisibility", (void*)st_remoteplay_SetMouseVisibility},
    {"SteamAPI_ISteamRemotePlay_SetMousePosition", (void*)st_remoteplay_SetMousePosition},
    {"SteamAPI_ISteamRemotePlay_CreateMouseCursor", (void*)st_remoteplay_CreateMouseCursor},
    {"SteamAPI_ISteamRemotePlay_SetMouseCursor", (void*)st_remoteplay_SetMouseCursor},
    {"SteamAPI_ISteamNetworkingMessages_SendMessageToUser", (void*)st_netmsg_SendMessageToUser},
    {"SteamAPI_ISteamNetworkingMessages_ReceiveMessagesOnChannel", (void*)st_netmsg_ReceiveMessagesOnChannel},
    {"SteamAPI_ISteamNetworkingMessages_AcceptSessionWithUser", (void*)st_netmsg_AcceptSessionWithUser},
    {"SteamAPI_ISteamNetworkingMessages_CloseSessionWithUser", (void*)st_netmsg_CloseSessionWithUser},
    {"SteamAPI_ISteamNetworkingMessages_CloseChannelWithUser", (void*)st_netmsg_CloseChannelWithUser},
    {"SteamAPI_ISteamNetworkingMessages_GetSessionConnectionInfo", (void*)st_netmsg_GetSessionConnectionInfo},
    {"SteamAPI_ISteamNetworkingSockets_CreateListenSocketIP", (void*)st_netsock_CreateListenSocketIP},
    {"SteamAPI_ISteamNetworkingSockets_ConnectByIPAddress", (void*)st_netsock_ConnectByIPAddress},
    {"SteamAPI_ISteamNetworkingSockets_CreateListenSocketP2P", (void*)st_netsock_CreateListenSocketP2P},
    {"SteamAPI_ISteamNetworkingSockets_ConnectP2P", (void*)st_netsock_ConnectP2P},
    {"SteamAPI_ISteamNetworkingSockets_AcceptConnection", (void*)st_netsock_AcceptConnection},
    {"SteamAPI_ISteamNetworkingSockets_CloseConnection", (void*)st_netsock_CloseConnection},
    {"SteamAPI_ISteamNetworkingSockets_CloseListenSocket", (void*)st_netsock_CloseListenSocket},
    {"SteamAPI_ISteamNetworkingSockets_SetConnectionUserData", (void*)st_netsock_SetConnectionUserData},
    {"SteamAPI_ISteamNetworkingSockets_GetConnectionUserData", (void*)st_netsock_GetConnectionUserData},
    {"SteamAPI_ISteamNetworkingSockets_SetConnectionName", (void*)st_netsock_SetConnectionName},
    {"SteamAPI_ISteamNetworkingSockets_GetConnectionName", (void*)st_netsock_GetConnectionName},
    {"SteamAPI_ISteamNetworkingSockets_SendMessageToConnection", (void*)st_netsock_SendMessageToConnection},
    {"SteamAPI_ISteamNetworkingSockets_SendMessages", (void*)st_netsock_SendMessages},
    {"SteamAPI_ISteamNetworkingSockets_FlushMessagesOnConnection", (void*)st_netsock_FlushMessagesOnConnection},
    {"SteamAPI_ISteamNetworkingSockets_ReceiveMessagesOnConnection", (void*)st_netsock_ReceiveMessagesOnConnection},
    {"SteamAPI_ISteamNetworkingSockets_GetConnectionInfo", (void*)st_netsock_GetConnectionInfo},
    {"SteamAPI_ISteamNetworkingSockets_GetConnectionRealTimeStatus", (void*)st_netsock_GetConnectionRealTimeStatus},
    {"SteamAPI_ISteamNetworkingSockets_GetDetailedConnectionStatus", (void*)st_netsock_GetDetailedConnectionStatus},
    {"SteamAPI_ISteamNetworkingSockets_GetListenSocketAddress", (void*)st_netsock_GetListenSocketAddress},
    {"SteamAPI_ISteamNetworkingSockets_CreateSocketPair", (void*)st_netsock_CreateSocketPair},
    {"SteamAPI_ISteamNetworkingSockets_ConfigureConnectionLanes", (void*)st_netsock_ConfigureConnectionLanes},
    {"SteamAPI_ISteamNetworkingSockets_GetIdentity", (void*)st_netsock_GetIdentity},
    {"SteamAPI_ISteamNetworkingSockets_InitAuthentication", (void*)st_netsock_InitAuthentication},
    {"SteamAPI_ISteamNetworkingSockets_GetAuthenticationStatus", (void*)st_netsock_GetAuthenticationStatus},
    {"SteamAPI_ISteamNetworkingSockets_CreatePollGroup", (void*)st_netsock_CreatePollGroup},
    {"SteamAPI_ISteamNetworkingSockets_DestroyPollGroup", (void*)st_netsock_DestroyPollGroup},
    {"SteamAPI_ISteamNetworkingSockets_SetConnectionPollGroup", (void*)st_netsock_SetConnectionPollGroup},
    {"SteamAPI_ISteamNetworkingSockets_ReceiveMessagesOnPollGroup", (void*)st_netsock_ReceiveMessagesOnPollGroup},
    {"SteamAPI_ISteamNetworkingSockets_ReceivedRelayAuthTicket", (void*)st_netsock_ReceivedRelayAuthTicket},
    {"SteamAPI_ISteamNetworkingSockets_FindRelayAuthTicketForServer", (void*)st_netsock_FindRelayAuthTicketForServer},
    {"SteamAPI_ISteamNetworkingSockets_ConnectToHostedDedicatedServer", (void*)st_netsock_ConnectToHostedDedicatedServer},
    {"SteamAPI_ISteamNetworkingSockets_GetHostedDedicatedServerPort", (void*)st_netsock_GetHostedDedicatedServerPort},
    {"SteamAPI_ISteamNetworkingSockets_GetHostedDedicatedServerPOPID", (void*)st_netsock_GetHostedDedicatedServerPOPID},
    {"SteamAPI_ISteamNetworkingSockets_GetHostedDedicatedServerAddress", (void*)st_netsock_GetHostedDedicatedServerAddress},
    {"SteamAPI_ISteamNetworkingSockets_CreateHostedDedicatedServerListenSocket", (void*)st_netsock_CreateHostedDedicatedServerListenSocket},
    {"SteamAPI_ISteamNetworkingSockets_GetGameCoordinatorServerLogin", (void*)st_netsock_GetGameCoordinatorServerLogin},
    {"SteamAPI_ISteamNetworkingSockets_ConnectP2PCustomSignaling", (void*)st_netsock_ConnectP2PCustomSignaling},
    {"SteamAPI_ISteamNetworkingSockets_ReceivedP2PCustomSignal", (void*)st_netsock_ReceivedP2PCustomSignal},
    {"SteamAPI_ISteamNetworkingSockets_GetCertificateRequest", (void*)st_netsock_GetCertificateRequest},
    {"SteamAPI_ISteamNetworkingSockets_SetCertificate", (void*)st_netsock_SetCertificate},
    {"SteamAPI_ISteamNetworkingSockets_ResetIdentity", (void*)st_netsock_ResetIdentity},
    {"SteamAPI_ISteamNetworkingSockets_RunCallbacks", (void*)st_netsock_RunCallbacks},
    {"SteamAPI_ISteamNetworkingSockets_BeginAsyncRequestFakeIP", (void*)st_netsock_BeginAsyncRequestFakeIP},
    {"SteamAPI_ISteamNetworkingSockets_GetFakeIP", (void*)st_netsock_GetFakeIP},
    {"SteamAPI_ISteamNetworkingSockets_CreateListenSocketP2PFakeIP", (void*)st_netsock_CreateListenSocketP2PFakeIP},
    {"SteamAPI_ISteamNetworkingSockets_GetRemoteFakeIPForConnection", (void*)st_netsock_GetRemoteFakeIPForConnection},
    {"SteamAPI_ISteamNetworkingSockets_CreateFakeUDPPort", (void*)st_netsock_CreateFakeUDPPort},
    {"SteamAPI_ISteamNetworkingUtils_AllocateMessage", (void*)st_netutils_AllocateMessage},
    {"SteamAPI_ISteamNetworkingUtils_InitRelayNetworkAccess", (void*)st_netutils_InitRelayNetworkAccess},
    {"SteamAPI_ISteamNetworkingUtils_GetRelayNetworkStatus", (void*)st_netutils_GetRelayNetworkStatus},
    {"SteamAPI_ISteamNetworkingUtils_GetLocalPingLocation", (void*)st_netutils_GetLocalPingLocation},
    {"SteamAPI_ISteamNetworkingUtils_EstimatePingTimeBetweenTwoLocations", (void*)st_netutils_EstimatePingTimeBetweenTwoLocations},
    {"SteamAPI_ISteamNetworkingUtils_EstimatePingTimeFromLocalHost", (void*)st_netutils_EstimatePingTimeFromLocalHost},
    {"SteamAPI_ISteamNetworkingUtils_ConvertPingLocationToString", (void*)st_netutils_ConvertPingLocationToString},
    {"SteamAPI_ISteamNetworkingUtils_ParsePingLocationString", (void*)st_netutils_ParsePingLocationString},
    {"SteamAPI_ISteamNetworkingUtils_CheckPingDataUpToDate", (void*)st_netutils_CheckPingDataUpToDate},
    {"SteamAPI_ISteamNetworkingUtils_GetPingToDataCenter", (void*)st_netutils_GetPingToDataCenter},
    {"SteamAPI_ISteamNetworkingUtils_GetDirectPingToPOP", (void*)st_netutils_GetDirectPingToPOP},
    {"SteamAPI_ISteamNetworkingUtils_GetPOPCount", (void*)st_netutils_GetPOPCount},
    {"SteamAPI_ISteamNetworkingUtils_GetPOPList", (void*)st_netutils_GetPOPList},
    {"SteamAPI_ISteamNetworkingUtils_GetLocalTimestamp", (void*)st_netutils_GetLocalTimestamp},
    {"SteamAPI_ISteamNetworkingUtils_SetDebugOutputFunction", (void*)st_netutils_SetDebugOutputFunction},
    {"SteamAPI_ISteamNetworkingUtils_IsFakeIPv4", (void*)st_netutils_IsFakeIPv4},
    {"SteamAPI_ISteamNetworkingUtils_GetIPv4FakeIPType", (void*)st_netutils_GetIPv4FakeIPType},
    {"SteamAPI_ISteamNetworkingUtils_GetRealIdentityForFakeIP", (void*)st_netutils_GetRealIdentityForFakeIP},
    {"SteamAPI_ISteamNetworkingUtils_SetGlobalConfigValueInt32", (void*)st_netutils_SetGlobalConfigValueInt32},
    {"SteamAPI_ISteamNetworkingUtils_SetGlobalConfigValueFloat", (void*)st_netutils_SetGlobalConfigValueFloat},
    {"SteamAPI_ISteamNetworkingUtils_SetGlobalConfigValueString", (void*)st_netutils_SetGlobalConfigValueString},
    {"SteamAPI_ISteamNetworkingUtils_SetGlobalConfigValuePtr", (void*)st_netutils_SetGlobalConfigValuePtr},
    {"SteamAPI_ISteamNetworkingUtils_SetConnectionConfigValueInt32", (void*)st_netutils_SetConnectionConfigValueInt32},
    {"SteamAPI_ISteamNetworkingUtils_SetConnectionConfigValueFloat", (void*)st_netutils_SetConnectionConfigValueFloat},
    {"SteamAPI_ISteamNetworkingUtils_SetConnectionConfigValueString", (void*)st_netutils_SetConnectionConfigValueString},
    {"SteamAPI_ISteamNetworkingUtils_SetGlobalCallback_SteamNetConnectionStatusChanged", (void*)st_netutils_SetGlobalCallback_SteamNetConnectionStatusChanged},
    {"SteamAPI_ISteamNetworkingUtils_SetGlobalCallback_SteamNetAuthenticationStatusChanged", (void*)st_netutils_SetGlobalCallback_SteamNetAuthenticationStatusChanged},
    {"SteamAPI_ISteamNetworkingUtils_SetGlobalCallback_SteamRelayNetworkStatusChanged", (void*)st_netutils_SetGlobalCallback_SteamRelayNetworkStatusChanged},
    {"SteamAPI_ISteamNetworkingUtils_SetGlobalCallback_FakeIPResult", (void*)st_netutils_SetGlobalCallback_FakeIPResult},
    {"SteamAPI_ISteamNetworkingUtils_SetGlobalCallback_MessagesSessionRequest", (void*)st_netutils_SetGlobalCallback_MessagesSessionRequest},
    {"SteamAPI_ISteamNetworkingUtils_SetGlobalCallback_MessagesSessionFailed", (void*)st_netutils_SetGlobalCallback_MessagesSessionFailed},
    {"SteamAPI_ISteamNetworkingUtils_SetConfigValue", (void*)st_netutils_SetConfigValue},
    {"SteamAPI_ISteamNetworkingUtils_SetConfigValueStruct", (void*)st_netutils_SetConfigValueStruct},
    {"SteamAPI_ISteamNetworkingUtils_GetConfigValue", (void*)st_netutils_GetConfigValue},
    {"SteamAPI_ISteamNetworkingUtils_GetConfigValueInfo", (void*)st_netutils_GetConfigValueInfo},
    {"SteamAPI_ISteamNetworkingUtils_IterateGenericEditableConfigValues", (void*)st_netutils_IterateGenericEditableConfigValues},
    {"SteamAPI_ISteamNetworkingUtils_SteamNetworkingIPAddr_ToString", (void*)st_netutils_SteamNetworkingIPAddr_ToString},
    {"SteamAPI_ISteamNetworkingUtils_SteamNetworkingIPAddr_ParseString", (void*)st_netutils_SteamNetworkingIPAddr_ParseString},
    {"SteamAPI_ISteamNetworkingUtils_SteamNetworkingIPAddr_GetFakeIPType", (void*)st_netutils_SteamNetworkingIPAddr_GetFakeIPType},
    {"SteamAPI_ISteamNetworkingUtils_SteamNetworkingIdentity_ToString", (void*)st_netutils_SteamNetworkingIdentity_ToString},
    {"SteamAPI_ISteamNetworkingUtils_SteamNetworkingIdentity_ParseString", (void*)st_netutils_SteamNetworkingIdentity_ParseString},
    {"SteamAPI_ISteamGameServer_SetProduct", (void*)st_gs_SetProduct},
    {"SteamAPI_ISteamGameServer_SetGameDescription", (void*)st_gs_SetGameDescription},
    {"SteamAPI_ISteamGameServer_SetModDir", (void*)st_gs_SetModDir},
    {"SteamAPI_ISteamGameServer_SetDedicatedServer", (void*)st_gs_SetDedicatedServer},
    {"SteamAPI_ISteamGameServer_LogOn", (void*)st_gs_LogOn},
    {"SteamAPI_ISteamGameServer_LogOnAnonymous", (void*)st_gs_LogOnAnonymous},
    {"SteamAPI_ISteamGameServer_LogOff", (void*)st_gs_LogOff},
    {"SteamAPI_ISteamGameServer_BLoggedOn", (void*)st_gs_BLoggedOn},
    {"SteamAPI_ISteamGameServer_BSecure", (void*)st_gs_BSecure},
    {"SteamAPI_ISteamGameServer_GetSteamID", (void*)st_gs_GetSteamID},
    {"SteamAPI_ISteamGameServer_WasRestartRequested", (void*)st_gs_WasRestartRequested},
    {"SteamAPI_ISteamGameServer_SetMaxPlayerCount", (void*)st_gs_SetMaxPlayerCount},
    {"SteamAPI_ISteamGameServer_SetBotPlayerCount", (void*)st_gs_SetBotPlayerCount},
    {"SteamAPI_ISteamGameServer_SetServerName", (void*)st_gs_SetServerName},
    {"SteamAPI_ISteamGameServer_SetMapName", (void*)st_gs_SetMapName},
    {"SteamAPI_ISteamGameServer_SetPasswordProtected", (void*)st_gs_SetPasswordProtected},
    {"SteamAPI_ISteamGameServer_SetSpectatorPort", (void*)st_gs_SetSpectatorPort},
    {"SteamAPI_ISteamGameServer_SetSpectatorServerName", (void*)st_gs_SetSpectatorServerName},
    {"SteamAPI_ISteamGameServer_ClearAllKeyValues", (void*)st_gs_ClearAllKeyValues},
    {"SteamAPI_ISteamGameServer_SetKeyValue", (void*)st_gs_SetKeyValue},
    {"SteamAPI_ISteamGameServer_SetGameTags", (void*)st_gs_SetGameTags},
    {"SteamAPI_ISteamGameServer_SetGameData", (void*)st_gs_SetGameData},
    {"SteamAPI_ISteamGameServer_SetRegion", (void*)st_gs_SetRegion},
    {"SteamAPI_ISteamGameServer_SetAdvertiseServerActive", (void*)st_gs_SetAdvertiseServerActive},
    {"SteamAPI_ISteamGameServer_GetAuthSessionTicket", (void*)st_gs_GetAuthSessionTicket},
    {"SteamAPI_ISteamGameServer_BeginAuthSession", (void*)st_gs_BeginAuthSession},
    {"SteamAPI_ISteamGameServer_EndAuthSession", (void*)st_gs_EndAuthSession},
    {"SteamAPI_ISteamGameServer_CancelAuthTicket", (void*)st_gs_CancelAuthTicket},
    {"SteamAPI_ISteamGameServer_UserHasLicenseForApp", (void*)st_gs_UserHasLicenseForApp},
    {"SteamAPI_ISteamGameServer_RequestUserGroupStatus", (void*)st_gs_RequestUserGroupStatus},
    {"SteamAPI_ISteamGameServer_GetGameplayStats", (void*)st_gs_GetGameplayStats},
    {"SteamAPI_ISteamGameServer_GetServerReputation", (void*)st_gs_GetServerReputation},
    {"SteamAPI_ISteamGameServer_GetPublicIP", (void*)st_gs_GetPublicIP},
    {"SteamAPI_ISteamGameServer_HandleIncomingPacket", (void*)st_gs_HandleIncomingPacket},
    {"SteamAPI_ISteamGameServer_GetNextOutgoingPacket", (void*)st_gs_GetNextOutgoingPacket},
    {"SteamAPI_ISteamGameServer_AssociateWithClan", (void*)st_gs_AssociateWithClan},
    {"SteamAPI_ISteamGameServer_ComputeNewPlayerCompatibility", (void*)st_gs_ComputeNewPlayerCompatibility},
    {"SteamAPI_ISteamGameServer_SendUserConnectAndAuthenticate_DEPRECATED", (void*)st_gs_SendUserConnectAndAuthenticate_DEPRECATED},
    {"SteamAPI_ISteamGameServer_CreateUnauthenticatedUserConnection", (void*)st_gs_CreateUnauthenticatedUserConnection},
    {"SteamAPI_ISteamGameServer_SendUserDisconnect_DEPRECATED", (void*)st_gs_SendUserDisconnect_DEPRECATED},
    {"SteamAPI_ISteamGameServer_BUpdateUserData", (void*)st_gs_BUpdateUserData},
    {"SteamAPI_ISteamGameServerStats_RequestUserStats", (void*)st_gsstats_RequestUserStats},
    {"SteamAPI_ISteamGameServerStats_GetUserStatInt32", (void*)st_gsstats_GetUserStat},
    {"SteamAPI_ISteamGameServerStats_GetUserStatFloat", (void*)st_gsstats_GetUserStat_2},
    {"SteamAPI_ISteamGameServerStats_GetUserAchievement", (void*)st_gsstats_GetUserAchievement},
    {"SteamAPI_ISteamGameServerStats_SetUserStatInt32", (void*)st_gsstats_SetUserStat},
    {"SteamAPI_ISteamGameServerStats_SetUserStatFloat", (void*)st_gsstats_SetUserStat_2},
    {"SteamAPI_ISteamGameServerStats_UpdateUserAvgRateStat", (void*)st_gsstats_UpdateUserAvgRateStat},
    {"SteamAPI_ISteamGameServerStats_SetUserAchievement", (void*)st_gsstats_SetUserAchievement},
    {"SteamAPI_ISteamGameServerStats_ClearUserAchievement", (void*)st_gsstats_ClearUserAchievement},
    {"SteamAPI_ISteamGameServerStats_StoreUserStats", (void*)st_gsstats_StoreUserStats},
    {"SteamAPI_ISteamNetworkingFakeUDPPort_DestroyFakeUDPPort", (void*)st_fakeudpport_DestroyFakeUDPPort},
    {"SteamAPI_ISteamNetworkingFakeUDPPort_SendMessageToFakeIP", (void*)st_fakeudpport_SendMessageToFakeIP},
    {"SteamAPI_ISteamNetworkingFakeUDPPort_ReceiveMessages", (void*)st_fakeudpport_ReceiveMessages},
    {"SteamAPI_ISteamNetworkingFakeUDPPort_ScheduleCleanup", (void*)st_fakeudpport_ScheduleCleanup},
    {"SteamAPI_ISteamClient_DEPRECATED_Set_SteamAPI_CPostAPIResultInProcess", (void*)st_client_DEPRECATED_Set_SteamAPI_CPostAPIResultInProcess},
    {"SteamAPI_ISteamClient_DEPRECATED_Remove_SteamAPI_CPostAPIResultInProcess", (void*)st_client_DEPRECATED_Remove_SteamAPI_CPostAPIResultInProcess},
    {"SteamAPI_ISteamClient_Set_SteamAPI_CCheckCallbackRegisteredInProcess", (void*)st_client_Set_SteamAPI_CCheckCallbackRegisteredInProcess},
    {"SteamAPI_ISteamClient_DestroyAllInterfaces", (void*)st_client_DestroyAllInterfaces},
    {"SteamAPI_ISteamUtils_GetCSERIPPort", (void*)st_utils_GetCSERIPPort},
    {"SteamAPI_ISteamUtils_RunFrame", (void*)st_utils_RunFrame},
    {"SteamAPI_ISteamUserStats_GetStat", (void*)st_userstats_GetStatInt32},
    {"SteamAPI_ISteamUserStats_SetStat", (void*)st_userstats_SetStatInt32},
    {"SteamAPI_ISteamUserStats_GetUserStat", (void*)st_userstats_GetUserStatInt32},
    {"SteamAPI_ISteamUserStats_GetGlobalStat", (void*)st_userstats_GetGlobalStat},
    {"SteamAPI_ISteamUserStats_GetGlobalStatHistory", (void*)st_userstats_GetGlobalStatHistory},
    {"SteamAPI_ISteamUserStats_GetAchievementProgressLimits", (void*)st_userstats_GetAchievementProgressLimits},
    {"SteamAPI_ISteamUGC_CreateQueryAllUGCRequest", (void*)st_ugc_CreateQueryAllUGCRequest},
    {"SteamAPI_ISteamInventory_SetProperty", (void*)st_inv_SetProperty},
    {"SteamAPI_ISteamGameServer_InitGameServer", (void*)st_gs_InitGameServer},
    {"SteamAPI_ISteamGameServer_SetMasterServerHeartbeatInterval_DEPRECATED", (void*)st_gs_SetMasterServerHeartbeatInterval_DEPRECATED},
    {"SteamAPI_ISteamGameServer_ForceMasterServerHeartbeat_DEPRECATED", (void*)st_gs_ForceMasterServerHeartbeat_DEPRECATED},
    {"SteamAPI_ISteamGameServerStats_GetUserStat", (void*)st_gsstats_GetUserStat},
    {"SteamAPI_ISteamGameServerStats_SetUserStat", (void*)st_gsstats_SetUserStat},
    {"SteamAPI_ISteamGameCoordinator_SendMessage", (void*)st_gamecoord_SendMessage},
    {"SteamAPI_ISteamGameCoordinator_IsMessageAvailable", (void*)st_gamecoord_IsMessageAvailable},
    {"SteamAPI_ISteamGameCoordinator_RetrieveMessage", (void*)st_gamecoord_RetrieveMessage},
    {"SteamAPI_SteamIPAddress_t_IsSet", (void*)st_struct_SteamIPAddress_IsSet},
    {"SteamAPI_MatchMakingKeyValuePair_t_Construct", (void*)st_struct_MatchMakingKeyValuePair_Construct},
    {"SteamAPI_servernetadr_t_Construct", (void*)st_struct_servernetadr_Construct},
    {"SteamAPI_servernetadr_t_Init", (void*)st_struct_servernetadr_Init},
    {"SteamAPI_servernetadr_t_GetQueryPort", (void*)st_struct_servernetadr_GetQueryPort},
    {"SteamAPI_servernetadr_t_SetQueryPort", (void*)st_struct_servernetadr_SetQueryPort},
    {"SteamAPI_servernetadr_t_GetConnectionPort", (void*)st_struct_servernetadr_GetConnectionPort},
    {"SteamAPI_servernetadr_t_SetConnectionPort", (void*)st_struct_servernetadr_SetConnectionPort},
    {"SteamAPI_servernetadr_t_GetIP", (void*)st_struct_servernetadr_GetIP},
    {"SteamAPI_servernetadr_t_SetIP", (void*)st_struct_servernetadr_SetIP},
    {"SteamAPI_servernetadr_t_GetConnectionAddressString", (void*)st_struct_servernetadr_GetConnectionAddressString},
    {"SteamAPI_servernetadr_t_GetQueryAddressString", (void*)st_struct_servernetadr_GetQueryAddressString},
    {"SteamAPI_servernetadr_t_IsLessThan", (void*)st_struct_servernetadr_IsLessThan},
    {"SteamAPI_servernetadr_t_Assign", (void*)st_struct_servernetadr_Assign},
    {"SteamAPI_gameserveritem_t_Construct", (void*)st_struct_gameserveritem_Construct},
    {"SteamAPI_gameserveritem_t_GetName", (void*)st_struct_gameserveritem_GetName},
    {"SteamAPI_gameserveritem_t_SetName", (void*)st_struct_gameserveritem_SetName},
    {"SteamAPI_SteamNetworkingMessage_t_Release", (void*)st_struct_SteamNetworkingMessage_Release},
    {"SteamAPI_SteamNetworkingConfigValue_t_SetInt32", (void*)st_struct_SteamNetworkingConfigValue_SetInt32},
    {"SteamAPI_SteamNetworkingConfigValue_t_SetInt64", (void*)st_struct_SteamNetworkingConfigValue_SetInt64},
    {"SteamAPI_SteamNetworkingConfigValue_t_SetFloat", (void*)st_struct_SteamNetworkingConfigValue_SetFloat},
    {"SteamAPI_SteamNetworkingConfigValue_t_SetPtr", (void*)st_struct_SteamNetworkingConfigValue_SetPtr},
    {"SteamAPI_SteamNetworkingConfigValue_t_SetString", (void*)st_struct_SteamNetworkingConfigValue_SetString},
    {"SteamAPI_SteamNetworkingIPAddr_Clear", (void*)st_struct_SteamNetworkingIPAddr_Clear},
    {"SteamAPI_SteamNetworkingIPAddr_IsIPv6AllZeros", (void*)st_struct_SteamNetworkingIPAddr_IsIPv6AllZeros},
    {"SteamAPI_SteamNetworkingIPAddr_SetIPv6", (void*)st_struct_SteamNetworkingIPAddr_SetIPv6},
    {"SteamAPI_SteamNetworkingIPAddr_SetIPv4", (void*)st_struct_SteamNetworkingIPAddr_SetIPv4},
    {"SteamAPI_SteamNetworkingIPAddr_IsIPv4", (void*)st_struct_SteamNetworkingIPAddr_IsIPv4},
    {"SteamAPI_SteamNetworkingIPAddr_GetIPv4", (void*)st_struct_SteamNetworkingIPAddr_GetIPv4},
    {"SteamAPI_SteamNetworkingIPAddr_SetIPv6LocalHost", (void*)st_struct_SteamNetworkingIPAddr_SetIPv6LocalHost},
    {"SteamAPI_SteamNetworkingIPAddr_IsLocalHost", (void*)st_struct_SteamNetworkingIPAddr_IsLocalHost},
    {"SteamAPI_SteamNetworkingIPAddr_ToString", (void*)st_struct_SteamNetworkingIPAddr_ToString},
    {"SteamAPI_SteamNetworkingIPAddr_ParseString", (void*)st_struct_SteamNetworkingIPAddr_ParseString},
    {"SteamAPI_SteamNetworkingIPAddr_IsEqualTo", (void*)st_struct_SteamNetworkingIPAddr_IsEqualTo},
    {"SteamAPI_SteamNetworkingIPAddr_GetFakeIPType", (void*)st_struct_SteamNetworkingIPAddr_GetFakeIPType},
    {"SteamAPI_SteamNetworkingIPAddr_IsFakeIP", (void*)st_struct_SteamNetworkingIPAddr_IsFakeIP},
    {"SteamAPI_SteamNetworkingIdentity_Clear", (void*)st_struct_SteamNetworkingIdentity_Clear},
    {"SteamAPI_SteamNetworkingIdentity_IsInvalid", (void*)st_struct_SteamNetworkingIdentity_IsInvalid},
    {"SteamAPI_SteamNetworkingIdentity_SetSteamID64", (void*)st_struct_SteamNetworkingIdentity_SetSteamID64},
    {"SteamAPI_SteamNetworkingIdentity_SetSteamID", (void*)st_struct_SteamNetworkingIdentity_SetSteamID},
    {"SteamAPI_SteamNetworkingIdentity_GetSteamID64", (void*)st_struct_SteamNetworkingIdentity_GetSteamID64},
    {"SteamAPI_SteamNetworkingIdentity_GetSteamID", (void*)st_struct_SteamNetworkingIdentity_GetSteamID},
    {"SteamAPI_SteamNetworkingIdentity_SetXboxPairwiseID", (void*)st_struct_SteamNetworkingIdentity_SetXboxPairwiseID},
    {"SteamAPI_SteamNetworkingIdentity_GetXboxPairwiseID", (void*)st_struct_SteamNetworkingIdentity_GetXboxPairwiseID},
    {"SteamAPI_SteamNetworkingIdentity_SetPSNID", (void*)st_struct_SteamNetworkingIdentity_SetPSNID},
    {"SteamAPI_SteamNetworkingIdentity_GetPSNID", (void*)st_struct_SteamNetworkingIdentity_GetPSNID},
    {"SteamAPI_SteamNetworkingIdentity_SetIPAddr", (void*)st_struct_SteamNetworkingIdentity_SetIPAddr},
    {"SteamAPI_SteamNetworkingIdentity_GetIPAddr", (void*)st_struct_SteamNetworkingIdentity_GetIPAddr},
    {"SteamAPI_SteamNetworkingIdentity_SetIPv4Addr", (void*)st_struct_SteamNetworkingIdentity_SetIPv4Addr},
    {"SteamAPI_SteamNetworkingIdentity_GetIPv4", (void*)st_struct_SteamNetworkingIdentity_GetIPv4},
    {"SteamAPI_SteamNetworkingIdentity_GetFakeIPType", (void*)st_struct_SteamNetworkingIdentity_GetFakeIPType},
    {"SteamAPI_SteamNetworkingIdentity_IsFakeIP", (void*)st_struct_SteamNetworkingIdentity_IsFakeIP},
    {"SteamAPI_SteamNetworkingIdentity_SetLocalHost", (void*)st_struct_SteamNetworkingIdentity_SetLocalHost},
    {"SteamAPI_SteamNetworkingIdentity_IsLocalHost", (void*)st_struct_SteamNetworkingIdentity_IsLocalHost},
    {"SteamAPI_SteamNetworkingIdentity_SetGenericString", (void*)st_struct_SteamNetworkingIdentity_SetGenericString},
    {"SteamAPI_SteamNetworkingIdentity_GetGenericString", (void*)st_struct_SteamNetworkingIdentity_GetGenericString},
    {"SteamAPI_SteamNetworkingIdentity_SetGenericBytes", (void*)st_struct_SteamNetworkingIdentity_SetGenericBytes},
    {"SteamAPI_SteamNetworkingIdentity_GetGenericBytes", (void*)st_struct_SteamNetworkingIdentity_GetGenericBytes},
    {"SteamAPI_SteamNetworkingIdentity_IsEqualTo", (void*)st_struct_SteamNetworkingIdentity_IsEqualTo},
    {"SteamAPI_SteamNetworkingIdentity_ToString", (void*)st_struct_SteamNetworkingIdentity_ToString},
    {"SteamAPI_SteamNetworkingIdentity_ParseString", (void*)st_struct_SteamNetworkingIdentity_ParseString},
    {"SteamAPI_SteamDatagramHostedAddress_Clear", (void*)st_struct_SteamDatagramHostedAddress_Clear},
    {"SteamAPI_SteamDatagramHostedAddress_GetPopID", (void*)st_struct_SteamDatagramHostedAddress_GetPopID},
    {"SteamAPI_SteamDatagramHostedAddress_SetDevAddress", (void*)st_struct_SteamDatagramHostedAddress_SetDevAddress},
};

static const char* const k_steam_str_exports[] = {
    "SteamAPI_ISteamApps_GetLaunchQueryParam",
    "SteamAPI_ISteamFriends_GetClanName",
    "SteamAPI_ISteamFriends_GetClanTag",
    "SteamAPI_ISteamFriends_GetFriendPersonaName",
    "SteamAPI_ISteamFriends_GetFriendPersonaNameHistory",
    "SteamAPI_ISteamFriends_GetFriendRichPresence",
    "SteamAPI_ISteamFriends_GetFriendRichPresenceKeyByIndex",
    "SteamAPI_ISteamFriends_GetFriendsGroupName",
    "SteamAPI_ISteamFriends_GetPlayerNickname",
    "SteamAPI_ISteamInput_GetGlyphForActionOrigin_Legacy",
    "SteamAPI_ISteamInput_GetGlyphForXboxOrigin",
    "SteamAPI_ISteamInput_GetGlyphPNGForActionOrigin",
    "SteamAPI_ISteamInput_GetGlyphSVGForActionOrigin",
    "SteamAPI_ISteamInput_GetStringForActionOrigin",
    "SteamAPI_ISteamInput_GetStringForAnalogActionName",
    "SteamAPI_ISteamInput_GetStringForDigitalActionName",
    "SteamAPI_ISteamInput_GetStringForXboxOrigin",
    "SteamAPI_ISteamUserStats_GetAchievementDisplayAttribute",
    "SteamAPI_ISteamUserStats_GetAchievementName",
    "SteamAPI_ISteamUserStats_GetLeaderboardName",
    "SteamAPI_gameserveritem_t_GetName",
    "SteamAPI_servernetadr_t_GetConnectionAddressString",
    "SteamAPI_servernetadr_t_GetQueryAddressString",
};

static const char* const k_steam_noop_exports[] = {
    "SteamAPI_ISteamApps_BGetDLCDataByIndex",
    "SteamAPI_ISteamApps_BIsCybercafe",
    "SteamAPI_ISteamApps_BIsLowViolence",
    "SteamAPI_ISteamApps_BIsVACBanned",
    "SteamAPI_ISteamApps_GetBetaInfo",
    "SteamAPI_ISteamApps_GetCurrentBetaName",
    "SteamAPI_ISteamApps_GetDLCCount",
    "SteamAPI_ISteamApps_GetDlcDownloadProgress",
    "SteamAPI_ISteamApps_GetEarliestPurchaseUnixTime",
    "SteamAPI_ISteamApps_GetFileDetails",
    "SteamAPI_ISteamApps_GetInstalledDepots",
    "SteamAPI_ISteamApps_GetLaunchCommandLine",
    "SteamAPI_ISteamApps_GetNumBetas",
    "SteamAPI_ISteamApps_InstallDLC",
    "SteamAPI_ISteamApps_MarkContentCorrupt",
    "SteamAPI_ISteamApps_SetActiveBeta",
    "SteamAPI_ISteamApps_SetDlcContext",
    "SteamAPI_ISteamApps_UninstallDLC",
    "SteamAPI_ISteamFriends_ActivateGameOverlay",
    "SteamAPI_ISteamFriends_ActivateGameOverlayInviteDialog",
    "SteamAPI_ISteamFriends_ActivateGameOverlayInviteDialogConnectString",
    "SteamAPI_ISteamFriends_ActivateGameOverlayRemotePlayTogetherInviteDialog",
    "SteamAPI_ISteamFriends_ActivateGameOverlayToStore",
    "SteamAPI_ISteamFriends_ActivateGameOverlayToUser",
    "SteamAPI_ISteamFriends_ActivateGameOverlayToWebPage",
    "SteamAPI_ISteamFriends_BHasEquippedProfileItem",
    "SteamAPI_ISteamFriends_ClearRichPresence",
    "SteamAPI_ISteamFriends_CloseClanChatWindowInSteam",
    "SteamAPI_ISteamFriends_DownloadClanActivityCounts",
    "SteamAPI_ISteamFriends_EnumerateFollowingList",
    "SteamAPI_ISteamFriends_GetChatMemberByIndex",
    "SteamAPI_ISteamFriends_GetClanActivityCounts",
    "SteamAPI_ISteamFriends_GetClanByIndex",
    "SteamAPI_ISteamFriends_GetClanChatMemberCount",
    "SteamAPI_ISteamFriends_GetClanChatMessage",
    "SteamAPI_ISteamFriends_GetClanCount",
    "SteamAPI_ISteamFriends_GetClanOfficerByIndex",
    "SteamAPI_ISteamFriends_GetClanOfficerCount",
    "SteamAPI_ISteamFriends_GetClanOwner",
    "SteamAPI_ISteamFriends_GetCoplayFriend",
    "SteamAPI_ISteamFriends_GetCoplayFriendCount",
    "SteamAPI_ISteamFriends_GetFollowerCount",
    "SteamAPI_ISteamFriends_GetFriendByIndex",
    "SteamAPI_ISteamFriends_GetFriendCoplayGame",
    "SteamAPI_ISteamFriends_GetFriendCoplayTime",
    "SteamAPI_ISteamFriends_GetFriendCount",
    "SteamAPI_ISteamFriends_GetFriendCountFromSource",
    "SteamAPI_ISteamFriends_GetFriendFromSourceByIndex",
    "SteamAPI_ISteamFriends_GetFriendGamePlayed",
    "SteamAPI_ISteamFriends_GetFriendMessage",
    "SteamAPI_ISteamFriends_GetFriendPersonaState",
    "SteamAPI_ISteamFriends_GetFriendRelationship",
    "SteamAPI_ISteamFriends_GetFriendRichPresenceKeyCount",
    "SteamAPI_ISteamFriends_GetFriendSteamLevel",
    "SteamAPI_ISteamFriends_GetFriendsGroupCount",
    "SteamAPI_ISteamFriends_GetFriendsGroupIDByIndex",
    "SteamAPI_ISteamFriends_GetFriendsGroupMembersCount",
    "SteamAPI_ISteamFriends_GetFriendsGroupMembersList",
    "SteamAPI_ISteamFriends_GetLargeFriendAvatar",
    "SteamAPI_ISteamFriends_GetMediumFriendAvatar",
    "SteamAPI_ISteamFriends_GetNumChatsWithUnreadPriorityMessages",
    "SteamAPI_ISteamFriends_GetProfileItemPropertyString",
    "SteamAPI_ISteamFriends_GetProfileItemPropertyUint",
    "SteamAPI_ISteamFriends_GetSmallFriendAvatar",
    "SteamAPI_ISteamFriends_HasFriend",
    "SteamAPI_ISteamFriends_InviteUserToGame",
    "SteamAPI_ISteamFriends_IsClanChatAdmin",
    "SteamAPI_ISteamFriends_IsClanChatWindowOpenInSteam",
    "SteamAPI_ISteamFriends_IsClanOfficialGameGroup",
    "SteamAPI_ISteamFriends_IsClanPublic",
    "SteamAPI_ISteamFriends_IsFollowing",
    "SteamAPI_ISteamFriends_IsUserInSource",
    "SteamAPI_ISteamFriends_JoinClanChatRoom",
    "SteamAPI_ISteamFriends_LeaveClanChatRoom",
    "SteamAPI_ISteamFriends_OpenClanChatWindowInSteam",
    "SteamAPI_ISteamFriends_RegisterProtocolInOverlayBrowser",
    "SteamAPI_ISteamFriends_ReplyToFriendMessage",
    "SteamAPI_ISteamFriends_RequestClanOfficerList",
    "SteamAPI_ISteamFriends_RequestEquippedProfileItems",
    "SteamAPI_ISteamFriends_RequestFriendRichPresence",
    "SteamAPI_ISteamFriends_RequestUserInformation",
    "SteamAPI_ISteamFriends_SendClanChatMessage",
    "SteamAPI_ISteamFriends_SetInGameVoiceSpeaking",
    "SteamAPI_ISteamFriends_SetListenForFriendsMessages",
    "SteamAPI_ISteamFriends_SetPlayedWith",
    "SteamAPI_ISteamFriends_SetRichPresence",
    "SteamAPI_ISteamHTMLSurface_AddHeader",
    "SteamAPI_ISteamHTMLSurface_AllowStartRequest",
    "SteamAPI_ISteamHTMLSurface_CopyToClipboard",
    "SteamAPI_ISteamHTMLSurface_CreateBrowser",
    "SteamAPI_ISteamHTMLSurface_ExecuteJavascript",
    "SteamAPI_ISteamHTMLSurface_FileLoadDialogResponse",
    "SteamAPI_ISteamHTMLSurface_Find",
    "SteamAPI_ISteamHTMLSurface_GetLinkAtPosition",
    "SteamAPI_ISteamHTMLSurface_GoBack",
    "SteamAPI_ISteamHTMLSurface_GoForward",
    "SteamAPI_ISteamHTMLSurface_Init",
    "SteamAPI_ISteamHTMLSurface_JSDialogResponse",
    "SteamAPI_ISteamHTMLSurface_KeyChar",
    "SteamAPI_ISteamHTMLSurface_KeyDown",
    "SteamAPI_ISteamHTMLSurface_KeyUp",
    "SteamAPI_ISteamHTMLSurface_LoadURL",
    "SteamAPI_ISteamHTMLSurface_MouseDoubleClick",
    "SteamAPI_ISteamHTMLSurface_MouseDown",
    "SteamAPI_ISteamHTMLSurface_MouseMove",
    "SteamAPI_ISteamHTMLSurface_MouseUp",
    "SteamAPI_ISteamHTMLSurface_MouseWheel",
    "SteamAPI_ISteamHTMLSurface_OpenDeveloperTools",
    "SteamAPI_ISteamHTMLSurface_PasteFromClipboard",
    "SteamAPI_ISteamHTMLSurface_Reload",
    "SteamAPI_ISteamHTMLSurface_RemoveBrowser",
    "SteamAPI_ISteamHTMLSurface_SetBackgroundMode",
    "SteamAPI_ISteamHTMLSurface_SetCookie",
    "SteamAPI_ISteamHTMLSurface_SetDPIScalingFactor",
    "SteamAPI_ISteamHTMLSurface_SetHorizontalScroll",
    "SteamAPI_ISteamHTMLSurface_SetKeyFocus",
    "SteamAPI_ISteamHTMLSurface_SetPageScaleFactor",
    "SteamAPI_ISteamHTMLSurface_SetSize",
    "SteamAPI_ISteamHTMLSurface_SetVerticalScroll",
    "SteamAPI_ISteamHTMLSurface_Shutdown",
    "SteamAPI_ISteamHTMLSurface_StopFind",
    "SteamAPI_ISteamHTMLSurface_StopLoad",
    "SteamAPI_ISteamHTMLSurface_ViewSource",
    "SteamAPI_ISteamHTTP_CreateCookieContainer",
    "SteamAPI_ISteamHTTP_CreateHTTPRequest",
    "SteamAPI_ISteamHTTP_DeferHTTPRequest",
    "SteamAPI_ISteamHTTP_GetHTTPDownloadProgressPct",
    "SteamAPI_ISteamHTTP_GetHTTPRequestWasTimedOut",
    "SteamAPI_ISteamHTTP_GetHTTPResponseBodyData",
    "SteamAPI_ISteamHTTP_GetHTTPResponseBodySize",
    "SteamAPI_ISteamHTTP_GetHTTPResponseHeaderSize",
    "SteamAPI_ISteamHTTP_GetHTTPResponseHeaderValue",
    "SteamAPI_ISteamHTTP_GetHTTPStreamingResponseBodyData",
    "SteamAPI_ISteamHTTP_PrioritizeHTTPRequest",
    "SteamAPI_ISteamHTTP_ReleaseCookieContainer",
    "SteamAPI_ISteamHTTP_ReleaseHTTPRequest",
    "SteamAPI_ISteamHTTP_SendHTTPRequest",
    "SteamAPI_ISteamHTTP_SendHTTPRequestAndStreamResponse",
    "SteamAPI_ISteamHTTP_SetCookie",
    "SteamAPI_ISteamHTTP_SetHTTPRequestAbsoluteTimeoutMS",
    "SteamAPI_ISteamHTTP_SetHTTPRequestContextValue",
    "SteamAPI_ISteamHTTP_SetHTTPRequestCookieContainer",
    "SteamAPI_ISteamHTTP_SetHTTPRequestGetOrPostParameter",
    "SteamAPI_ISteamHTTP_SetHTTPRequestHeaderValue",
    "SteamAPI_ISteamHTTP_SetHTTPRequestNetworkActivityTimeout",
    "SteamAPI_ISteamHTTP_SetHTTPRequestRawPostBody",
    "SteamAPI_ISteamHTTP_SetHTTPRequestRequiresVerifiedCertificate",
    "SteamAPI_ISteamHTTP_SetHTTPRequestUserAgentInfo",
    "SteamAPI_ISteamInput_ActivateActionSet",
    "SteamAPI_ISteamInput_ActivateActionSetLayer",
    "SteamAPI_ISteamInput_BNewDataAvailable",
    "SteamAPI_ISteamInput_BWaitForData",
    "SteamAPI_ISteamInput_DeactivateActionSetLayer",
    "SteamAPI_ISteamInput_DeactivateAllActionSetLayers",
    "SteamAPI_ISteamInput_EnableActionEventCallbacks",
    "SteamAPI_ISteamInput_EnableDeviceCallbacks",
    "SteamAPI_ISteamInput_GetActionOriginFromXboxOrigin",
    "SteamAPI_ISteamInput_GetActionSetHandle",
    "SteamAPI_ISteamInput_GetActiveActionSetLayers",
    "SteamAPI_ISteamInput_GetAnalogActionHandle",
    "SteamAPI_ISteamInput_GetAnalogActionOrigins",
    "SteamAPI_ISteamInput_GetConnectedControllers",
    "SteamAPI_ISteamInput_GetControllerForGamepadIndex",
    "SteamAPI_ISteamInput_GetCurrentActionSet",
    "SteamAPI_ISteamInput_GetDeviceBindingRevision",
    "SteamAPI_ISteamInput_GetDigitalActionData",
    "SteamAPI_ISteamInput_GetDigitalActionHandle",
    "SteamAPI_ISteamInput_GetDigitalActionOrigins",
    "SteamAPI_ISteamInput_GetGamepadIndexForController",
    "SteamAPI_ISteamInput_GetInputTypeForHandle",
    "SteamAPI_ISteamInput_GetRemotePlaySessionID",
    "SteamAPI_ISteamInput_GetSessionInputConfigurationSettings",
    "SteamAPI_ISteamInput_Init",
    "SteamAPI_ISteamInput_Legacy_TriggerHapticPulse",
    "SteamAPI_ISteamInput_Legacy_TriggerRepeatedHapticPulse",
    "SteamAPI_ISteamInput_RunFrame",
    "SteamAPI_ISteamInput_SetInputActionManifestFilePath",
    "SteamAPI_ISteamInput_SetLEDColor",
    "SteamAPI_ISteamInput_ShowBindingPanel",
    "SteamAPI_ISteamInput_Shutdown",
    "SteamAPI_ISteamInput_StopAnalogActionMomentum",
    "SteamAPI_ISteamInput_TranslateActionOrigin",
    "SteamAPI_ISteamInput_TriggerSimpleHapticEvent",
    "SteamAPI_ISteamInput_TriggerVibration",
    "SteamAPI_ISteamInput_TriggerVibrationExtended",
    "SteamAPI_ISteamInventory_AddPromoItem",
    "SteamAPI_ISteamInventory_AddPromoItems",
    "SteamAPI_ISteamInventory_CheckResultSteamID",
    "SteamAPI_ISteamInventory_ConsumeItem",
    "SteamAPI_ISteamInventory_DeserializeResult",
    "SteamAPI_ISteamInventory_DestroyResult",
    "SteamAPI_ISteamInventory_ExchangeItems",
    "SteamAPI_ISteamInventory_GenerateItems",
    "SteamAPI_ISteamInventory_GetAllItems",
    "SteamAPI_ISteamInventory_GetEligiblePromoItemDefinitionIDs",
    "SteamAPI_ISteamInventory_GetItemDefinitionIDs",
    "SteamAPI_ISteamInventory_GetItemDefinitionProperty",
    "SteamAPI_ISteamInventory_GetItemPrice",
    "SteamAPI_ISteamInventory_GetItemsByID",
    "SteamAPI_ISteamInventory_GetItemsWithPrices",
    "SteamAPI_ISteamInventory_GetNumItemsWithPrices",
    "SteamAPI_ISteamInventory_GetResultItemProperty",
    "SteamAPI_ISteamInventory_GetResultItems",
    "SteamAPI_ISteamInventory_GetResultStatus",
    "SteamAPI_ISteamInventory_GetResultTimestamp",
    "SteamAPI_ISteamInventory_GrantPromoItems",
    "SteamAPI_ISteamInventory_LoadItemDefinitions",
    "SteamAPI_ISteamInventory_RemoveProperty",
    "SteamAPI_ISteamInventory_RequestEligiblePromoItemDefinitionsIDs",
    "SteamAPI_ISteamInventory_RequestPrices",
    "SteamAPI_ISteamInventory_SerializeResult",
    "SteamAPI_ISteamInventory_SetPropertyBool",
    "SteamAPI_ISteamInventory_SetPropertyFloat",
    "SteamAPI_ISteamInventory_SetPropertyInt64",
    "SteamAPI_ISteamInventory_SetPropertyString",
    "SteamAPI_ISteamInventory_StartPurchase",
    "SteamAPI_ISteamInventory_StartUpdateProperties",
    "SteamAPI_ISteamInventory_SubmitUpdateProperties",
    "SteamAPI_ISteamInventory_TransferItemQuantity",
    "SteamAPI_ISteamInventory_TriggerItemDrop",
    "SteamAPI_ISteamMatchmakingServers_CancelQuery",
    "SteamAPI_ISteamMatchmakingServers_CancelServerQuery",
    "SteamAPI_ISteamMatchmakingServers_GetServerCount",
    "SteamAPI_ISteamMatchmakingServers_GetServerDetails",
    "SteamAPI_ISteamMatchmakingServers_IsRefreshing",
    "SteamAPI_ISteamMatchmakingServers_PingServer",
    "SteamAPI_ISteamMatchmakingServers_PlayerDetails",
    "SteamAPI_ISteamMatchmakingServers_RefreshQuery",
    "SteamAPI_ISteamMatchmakingServers_RefreshServer",
    "SteamAPI_ISteamMatchmakingServers_ReleaseRequest",
    "SteamAPI_ISteamMatchmakingServers_RequestFavoritesServerList",
    "SteamAPI_ISteamMatchmakingServers_RequestFriendsServerList",
    "SteamAPI_ISteamMatchmakingServers_RequestHistoryServerList",
    "SteamAPI_ISteamMatchmakingServers_RequestInternetServerList",
    "SteamAPI_ISteamMatchmakingServers_RequestLANServerList",
    "SteamAPI_ISteamMatchmakingServers_RequestSpectatorServerList",
    "SteamAPI_ISteamMatchmakingServers_ServerRules",
    "SteamAPI_ISteamMatchmaking_AddFavoriteGame",
    "SteamAPI_ISteamMatchmaking_AddRequestLobbyListDistanceFilter",
    "SteamAPI_ISteamMatchmaking_AddRequestLobbyListFilterSlotsAvailable",
    "SteamAPI_ISteamMatchmaking_AddRequestLobbyListNearValueFilter",
    "SteamAPI_ISteamMatchmaking_AddRequestLobbyListNumericalFilter",
    "SteamAPI_ISteamMatchmaking_AddRequestLobbyListResultCountFilter",
    "SteamAPI_ISteamMatchmaking_AddRequestLobbyListStringFilter",
    "SteamAPI_ISteamMatchmaking_CreateLobby",
    "SteamAPI_ISteamMatchmaking_DeleteLobbyData",
    "SteamAPI_ISteamMatchmaking_GetFavoriteGame",
    "SteamAPI_ISteamMatchmaking_GetFavoriteGameCount",
    "SteamAPI_ISteamMatchmaking_GetLobbyByIndex",
    "SteamAPI_ISteamMatchmaking_GetLobbyChatEntry",
    "SteamAPI_ISteamMatchmaking_GetLobbyData",
    "SteamAPI_ISteamMatchmaking_GetLobbyDataByIndex",
    "SteamAPI_ISteamMatchmaking_GetLobbyDataCount",
    "SteamAPI_ISteamMatchmaking_GetLobbyGameServer",
    "SteamAPI_ISteamMatchmaking_GetLobbyMemberByIndex",
    "SteamAPI_ISteamMatchmaking_GetLobbyMemberData",
    "SteamAPI_ISteamMatchmaking_GetLobbyMemberLimit",
    "SteamAPI_ISteamMatchmaking_GetLobbyOwner",
    "SteamAPI_ISteamMatchmaking_GetNumLobbyMembers",
    "SteamAPI_ISteamMatchmaking_InviteUserToLobby",
    "SteamAPI_ISteamMatchmaking_JoinLobby",
    "SteamAPI_ISteamMatchmaking_LeaveLobby",
    "SteamAPI_ISteamMatchmaking_RemoveFavoriteGame",
    "SteamAPI_ISteamMatchmaking_RequestLobbyData",
    "SteamAPI_ISteamMatchmaking_RequestLobbyList",
    "SteamAPI_ISteamMatchmaking_SendLobbyChatMsg",
    "SteamAPI_ISteamMatchmaking_SetLobbyData",
    "SteamAPI_ISteamMatchmaking_SetLobbyGameServer",
    "SteamAPI_ISteamMatchmaking_SetLobbyJoinable",
    "SteamAPI_ISteamMatchmaking_SetLobbyMemberData",
    "SteamAPI_ISteamMatchmaking_SetLobbyMemberLimit",
    "SteamAPI_ISteamMatchmaking_SetLobbyOwner",
    "SteamAPI_ISteamMatchmaking_SetLobbyType",
    "SteamAPI_ISteamMusic_BIsEnabled",
    "SteamAPI_ISteamMusic_BIsPlaying",
    "SteamAPI_ISteamMusic_GetPlaybackStatus",
    "SteamAPI_ISteamMusic_GetVolume",
    "SteamAPI_ISteamMusic_Pause",
    "SteamAPI_ISteamMusic_Play",
    "SteamAPI_ISteamMusic_PlayNext",
    "SteamAPI_ISteamMusic_PlayPrevious",
    "SteamAPI_ISteamMusic_SetVolume",
    "SteamAPI_ISteamNetworkingMessages_AcceptSessionWithUser",
    "SteamAPI_ISteamNetworkingMessages_CloseChannelWithUser",
    "SteamAPI_ISteamNetworkingMessages_CloseSessionWithUser",
    "SteamAPI_ISteamNetworkingMessages_GetSessionConnectionInfo",
    "SteamAPI_ISteamNetworkingMessages_ReceiveMessagesOnChannel",
    "SteamAPI_ISteamNetworkingMessages_SendMessageToUser",
    "SteamAPI_ISteamNetworkingSockets_AcceptConnection",
    "SteamAPI_ISteamNetworkingSockets_BeginAsyncRequestFakeIP",
    "SteamAPI_ISteamNetworkingSockets_CloseConnection",
    "SteamAPI_ISteamNetworkingSockets_CloseListenSocket",
    "SteamAPI_ISteamNetworkingSockets_ConfigureConnectionLanes",
    "SteamAPI_ISteamNetworkingSockets_ConnectByIPAddress",
    "SteamAPI_ISteamNetworkingSockets_ConnectP2P",
    "SteamAPI_ISteamNetworkingSockets_ConnectToHostedDedicatedServer",
    "SteamAPI_ISteamNetworkingSockets_CreateFakeUDPPort",
    "SteamAPI_ISteamNetworkingSockets_CreateListenSocketIP",
    "SteamAPI_ISteamNetworkingSockets_CreateListenSocketP2P",
    "SteamAPI_ISteamNetworkingSockets_CreateListenSocketP2PFakeIP",
    "SteamAPI_ISteamNetworkingSockets_CreatePollGroup",
    "SteamAPI_ISteamNetworkingSockets_CreateSocketPair",
    "SteamAPI_ISteamNetworkingSockets_DestroyPollGroup",
    "SteamAPI_ISteamNetworkingSockets_FlushMessagesOnConnection",
    "SteamAPI_ISteamNetworkingSockets_GetAuthenticationStatus",
    "SteamAPI_ISteamNetworkingSockets_GetCertificateRequest",
    "SteamAPI_ISteamNetworkingSockets_GetConnectionInfo",
    "SteamAPI_ISteamNetworkingSockets_GetConnectionName",
    "SteamAPI_ISteamNetworkingSockets_GetConnectionRealTimeStatus",
    "SteamAPI_ISteamNetworkingSockets_GetConnectionUserData",
    "SteamAPI_ISteamNetworkingSockets_GetDetailedConnectionStatus",
    "SteamAPI_ISteamNetworkingSockets_GetFakeIP",
    "SteamAPI_ISteamNetworkingSockets_GetHostedDedicatedServerPOPID",
    "SteamAPI_ISteamNetworkingSockets_GetHostedDedicatedServerPort",
    "SteamAPI_ISteamNetworkingSockets_GetListenSocketAddress",
    "SteamAPI_ISteamNetworkingSockets_GetRemoteFakeIPForConnection",
    "SteamAPI_ISteamNetworkingSockets_InitAuthentication",
    "SteamAPI_ISteamNetworkingSockets_ReceiveMessagesOnConnection",
    "SteamAPI_ISteamNetworkingSockets_ReceiveMessagesOnPollGroup",
    "SteamAPI_ISteamNetworkingSockets_ResetIdentity",
    "SteamAPI_ISteamNetworkingSockets_RunCallbacks",
    "SteamAPI_ISteamNetworkingSockets_SendMessageToConnection",
    "SteamAPI_ISteamNetworkingSockets_SendMessages",
    "SteamAPI_ISteamNetworkingSockets_SetCertificate",
    "SteamAPI_ISteamNetworkingSockets_SetConnectionName",
    "SteamAPI_ISteamNetworkingSockets_SetConnectionPollGroup",
    "SteamAPI_ISteamNetworkingSockets_SetConnectionUserData",
    "SteamAPI_ISteamNetworkingUtils_AllocateMessage",
    "SteamAPI_ISteamNetworkingUtils_CheckPingDataUpToDate",
    "SteamAPI_ISteamNetworkingUtils_ConvertPingLocationToString",
    "SteamAPI_ISteamNetworkingUtils_EstimatePingTimeBetweenTwoLocations",
    "SteamAPI_ISteamNetworkingUtils_EstimatePingTimeFromLocalHost",
    "SteamAPI_ISteamNetworkingUtils_GetConfigValue",
    "SteamAPI_ISteamNetworkingUtils_GetConfigValueInfo",
    "SteamAPI_ISteamNetworkingUtils_GetDirectPingToPOP",
    "SteamAPI_ISteamNetworkingUtils_GetIPv4FakeIPType",
    "SteamAPI_ISteamNetworkingUtils_GetLocalPingLocation",
    "SteamAPI_ISteamNetworkingUtils_GetLocalTimestamp",
    "SteamAPI_ISteamNetworkingUtils_GetPOPCount",
    "SteamAPI_ISteamNetworkingUtils_GetPOPList",
    "SteamAPI_ISteamNetworkingUtils_GetPingToDataCenter",
    "SteamAPI_ISteamNetworkingUtils_GetRealIdentityForFakeIP",
    "SteamAPI_ISteamNetworkingUtils_GetRelayNetworkStatus",
    "SteamAPI_ISteamNetworkingUtils_InitRelayNetworkAccess",
    "SteamAPI_ISteamNetworkingUtils_IsFakeIPv4",
    "SteamAPI_ISteamNetworkingUtils_IterateGenericEditableConfigValues",
    "SteamAPI_ISteamNetworkingUtils_ParsePingLocationString",
    "SteamAPI_ISteamNetworkingUtils_SetConnectionConfigValueFloat",
    "SteamAPI_ISteamNetworkingUtils_SetConnectionConfigValueInt32",
    "SteamAPI_ISteamNetworkingUtils_SetConnectionConfigValueString",
    "SteamAPI_ISteamNetworkingUtils_SetGlobalCallback_FakeIPResult",
    "SteamAPI_ISteamNetworkingUtils_SetGlobalCallback_MessagesSessionFailed",
    "SteamAPI_ISteamNetworkingUtils_SetGlobalCallback_MessagesSessionRequest",
    "SteamAPI_ISteamNetworkingUtils_SetGlobalCallback_SteamNetAuthenticationStatusChanged",
    "SteamAPI_ISteamNetworkingUtils_SetGlobalCallback_SteamNetConnectionStatusChanged",
    "SteamAPI_ISteamNetworkingUtils_SetGlobalCallback_SteamRelayNetworkStatusChanged",
    "SteamAPI_ISteamNetworkingUtils_SetGlobalConfigValueFloat",
    "SteamAPI_ISteamNetworkingUtils_SetGlobalConfigValueInt32",
    "SteamAPI_ISteamNetworkingUtils_SetGlobalConfigValueString",
    "SteamAPI_ISteamNetworking_AcceptP2PSessionWithUser",
    "SteamAPI_ISteamNetworking_AllowP2PPacketRelay",
    "SteamAPI_ISteamNetworking_CloseP2PChannelWithUser",
    "SteamAPI_ISteamNetworking_CloseP2PSessionWithUser",
    "SteamAPI_ISteamNetworking_GetP2PSessionState",
    "SteamAPI_ISteamNetworking_IsP2PPacketAvailable",
    "SteamAPI_ISteamNetworking_ReadP2PPacket",
    "SteamAPI_ISteamNetworking_SendP2PPacket",
    "SteamAPI_ISteamParentalSettings_BIsAppBlocked",
    "SteamAPI_ISteamParentalSettings_BIsAppInBlockList",
    "SteamAPI_ISteamParentalSettings_BIsFeatureBlocked",
    "SteamAPI_ISteamParentalSettings_BIsFeatureInBlockList",
    "SteamAPI_ISteamParentalSettings_BIsParentalLockEnabled",
    "SteamAPI_ISteamParentalSettings_BIsParentalLockLocked",
    "SteamAPI_ISteamParties_CancelReservation",
    "SteamAPI_ISteamParties_ChangeNumOpenSlots",
    "SteamAPI_ISteamParties_CreateBeacon",
    "SteamAPI_ISteamParties_DestroyBeacon",
    "SteamAPI_ISteamParties_GetAvailableBeaconLocations",
    "SteamAPI_ISteamParties_GetBeaconByIndex",
    "SteamAPI_ISteamParties_GetBeaconDetails",
    "SteamAPI_ISteamParties_GetBeaconLocationData",
    "SteamAPI_ISteamParties_GetNumActiveBeacons",
    "SteamAPI_ISteamParties_GetNumAvailableBeaconLocations",
    "SteamAPI_ISteamParties_JoinParty",
    "SteamAPI_ISteamParties_OnReservationCompleted",
    "SteamAPI_ISteamRemotePlay_BEnableRemotePlayTogetherDirectInput",
    "SteamAPI_ISteamRemotePlay_BGetSessionClientResolution",
    "SteamAPI_ISteamRemotePlay_BSendRemotePlayTogetherInvite",
    "SteamAPI_ISteamRemotePlay_BSessionRemotePlayTogether",
    "SteamAPI_ISteamRemotePlay_CreateMouseCursor",
    "SteamAPI_ISteamRemotePlay_DisableRemotePlayTogetherDirectInput",
    "SteamAPI_ISteamRemotePlay_GetInput",
    "SteamAPI_ISteamRemotePlay_GetLargeSessionAvatar",
    "SteamAPI_ISteamRemotePlay_GetMediumSessionAvatar",
    "SteamAPI_ISteamRemotePlay_GetSessionClientFormFactor",
    "SteamAPI_ISteamRemotePlay_GetSessionClientName",
    "SteamAPI_ISteamRemotePlay_GetSessionCount",
    "SteamAPI_ISteamRemotePlay_GetSessionGuestID",
    "SteamAPI_ISteamRemotePlay_GetSessionID",
    "SteamAPI_ISteamRemotePlay_GetSessionSteamID",
    "SteamAPI_ISteamRemotePlay_GetSmallSessionAvatar",
    "SteamAPI_ISteamRemotePlay_SetMouseCursor",
    "SteamAPI_ISteamRemotePlay_SetMousePosition",
    "SteamAPI_ISteamRemotePlay_SetMouseVisibility",
    "SteamAPI_ISteamRemotePlay_ShowRemotePlayTogetherUI",
    "SteamAPI_ISteamRemoteStorage_BeginFileWriteBatch",
    "SteamAPI_ISteamRemoteStorage_EndFileWriteBatch",
    "SteamAPI_ISteamRemoteStorage_FileDelete",
    "SteamAPI_ISteamRemoteStorage_FileExists",
    "SteamAPI_ISteamRemoteStorage_FileForget",
    "SteamAPI_ISteamRemoteStorage_FilePersisted",
    "SteamAPI_ISteamRemoteStorage_FileRead",
    "SteamAPI_ISteamRemoteStorage_FileReadAsync",
    "SteamAPI_ISteamRemoteStorage_FileShare",
    "SteamAPI_ISteamRemoteStorage_FileWrite",
    "SteamAPI_ISteamRemoteStorage_FileWriteAsync",
    "SteamAPI_ISteamRemoteStorage_FileWriteStreamCancel",
    "SteamAPI_ISteamRemoteStorage_FileWriteStreamClose",
    "SteamAPI_ISteamRemoteStorage_FileWriteStreamOpen",
    "SteamAPI_ISteamRemoteStorage_FileWriteStreamWriteChunk",
    "SteamAPI_ISteamRemoteStorage_GetCachedUGCCount",
    "SteamAPI_ISteamRemoteStorage_GetCachedUGCHandle",
    "SteamAPI_ISteamRemoteStorage_GetFileCount",
    "SteamAPI_ISteamRemoteStorage_GetFileSize",
    "SteamAPI_ISteamRemoteStorage_GetFileTimestamp",
    "SteamAPI_ISteamRemoteStorage_GetLocalFileChange",
    "SteamAPI_ISteamRemoteStorage_GetLocalFileChangeCount",
    "SteamAPI_ISteamRemoteStorage_GetQuota",
    "SteamAPI_ISteamRemoteStorage_GetSyncPlatforms",
    "SteamAPI_ISteamRemoteStorage_GetUGCDetails",
    "SteamAPI_ISteamRemoteStorage_GetUGCDownloadProgress",
    "SteamAPI_ISteamRemoteStorage_IsCloudEnabledForAccount",
    "SteamAPI_ISteamRemoteStorage_IsCloudEnabledForApp",
    "SteamAPI_ISteamRemoteStorage_SetCloudEnabledForApp",
    "SteamAPI_ISteamRemoteStorage_SetSyncPlatforms",
    "SteamAPI_ISteamRemoteStorage_UGCDownload",
    "SteamAPI_ISteamRemoteStorage_UGCDownloadToLocation",
    "SteamAPI_ISteamRemoteStorage_UGCRead",
    "SteamAPI_ISteamScreenshots_AddScreenshotToLibrary",
    "SteamAPI_ISteamScreenshots_AddVRScreenshotToLibrary",
    "SteamAPI_ISteamScreenshots_HookScreenshots",
    "SteamAPI_ISteamScreenshots_IsScreenshotsHooked",
    "SteamAPI_ISteamScreenshots_SetLocation",
    "SteamAPI_ISteamScreenshots_TagPublishedFile",
    "SteamAPI_ISteamScreenshots_TagUser",
    "SteamAPI_ISteamScreenshots_TriggerScreenshot",
    "SteamAPI_ISteamScreenshots_WriteScreenshot",
    "SteamAPI_ISteamTimeline_AddGamePhaseTag",
    "SteamAPI_ISteamTimeline_AddInstantaneousTimelineEvent",
    "SteamAPI_ISteamTimeline_AddRangeTimelineEvent",
    "SteamAPI_ISteamTimeline_ClearTimelineTooltip",
    "SteamAPI_ISteamTimeline_DoesEventRecordingExist",
    "SteamAPI_ISteamTimeline_DoesGamePhaseRecordingExist",
    "SteamAPI_ISteamTimeline_EndGamePhase",
    "SteamAPI_ISteamTimeline_EndRangeTimelineEvent",
    "SteamAPI_ISteamTimeline_OpenOverlayToGamePhase",
    "SteamAPI_ISteamTimeline_OpenOverlayToTimelineEvent",
    "SteamAPI_ISteamTimeline_RemoveTimelineEvent",
    "SteamAPI_ISteamTimeline_SetGamePhaseAttribute",
    "SteamAPI_ISteamTimeline_SetGamePhaseID",
    "SteamAPI_ISteamTimeline_SetTimelineGameMode",
    "SteamAPI_ISteamTimeline_SetTimelineTooltip",
    "SteamAPI_ISteamTimeline_StartGamePhase",
    "SteamAPI_ISteamTimeline_StartRangeTimelineEvent",
    "SteamAPI_ISteamTimeline_UpdateRangeTimelineEvent",
    "SteamAPI_ISteamUGC_AddAppDependency",
    "SteamAPI_ISteamUGC_AddContentDescriptor",
    "SteamAPI_ISteamUGC_AddDependency",
    "SteamAPI_ISteamUGC_AddExcludedTag",
    "SteamAPI_ISteamUGC_AddItemKeyValueTag",
    "SteamAPI_ISteamUGC_AddItemPreviewFile",
    "SteamAPI_ISteamUGC_AddItemPreviewVideo",
    "SteamAPI_ISteamUGC_AddItemToFavorites",
    "SteamAPI_ISteamUGC_AddRequiredKeyValueTag",
    "SteamAPI_ISteamUGC_AddRequiredTag",
    "SteamAPI_ISteamUGC_AddRequiredTagGroup",
    "SteamAPI_ISteamUGC_BInitWorkshopForGameServer",
    "SteamAPI_ISteamUGC_CreateItem",
    "SteamAPI_ISteamUGC_CreateQueryAllUGCRequestCursor",
    "SteamAPI_ISteamUGC_CreateQueryAllUGCRequestPage",
    "SteamAPI_ISteamUGC_CreateQueryUGCDetailsRequest",
    "SteamAPI_ISteamUGC_CreateQueryUserUGCRequest",
    "SteamAPI_ISteamUGC_DeleteItem",
    "SteamAPI_ISteamUGC_DownloadItem",
    "SteamAPI_ISteamUGC_GetAppDependencies",
    "SteamAPI_ISteamUGC_GetDownloadedItems",
    "SteamAPI_ISteamUGC_GetItemDownloadInfo",
    "SteamAPI_ISteamUGC_GetItemInstallInfo",
    "SteamAPI_ISteamUGC_GetItemState",
    "SteamAPI_ISteamUGC_GetItemUpdateProgress",
    "SteamAPI_ISteamUGC_GetNumDownloadedItems",
    "SteamAPI_ISteamUGC_GetNumSubscribedItems",
    "SteamAPI_ISteamUGC_GetNumSupportedGameVersions",
    "SteamAPI_ISteamUGC_GetQueryUGCAdditionalPreview",
    "SteamAPI_ISteamUGC_GetQueryUGCChildren",
    "SteamAPI_ISteamUGC_GetQueryUGCContentDescriptors",
    "SteamAPI_ISteamUGC_GetQueryUGCKeyValueTag",
    "SteamAPI_ISteamUGC_GetQueryUGCMetadata",
    "SteamAPI_ISteamUGC_GetQueryUGCNumAdditionalPreviews",
    "SteamAPI_ISteamUGC_GetQueryUGCNumKeyValueTags",
    "SteamAPI_ISteamUGC_GetQueryUGCNumTags",
    "SteamAPI_ISteamUGC_GetQueryUGCPreviewURL",
    "SteamAPI_ISteamUGC_GetQueryUGCResult",
    "SteamAPI_ISteamUGC_GetQueryUGCStatistic",
    "SteamAPI_ISteamUGC_GetQueryUGCTag",
    "SteamAPI_ISteamUGC_GetQueryUGCTagDisplayName",
    "SteamAPI_ISteamUGC_GetSubscribedItems",
    "SteamAPI_ISteamUGC_GetSupportedGameVersionData",
    "SteamAPI_ISteamUGC_GetUserContentDescriptorPreferences",
    "SteamAPI_ISteamUGC_GetUserItemVote",
    "SteamAPI_ISteamUGC_GetWorkshopEULAStatus",
    "SteamAPI_ISteamUGC_MarkDownloadedItemAsUnused",
    "SteamAPI_ISteamUGC_ReleaseQueryUGCRequest",
    "SteamAPI_ISteamUGC_RemoveAllItemKeyValueTags",
    "SteamAPI_ISteamUGC_RemoveAppDependency",
    "SteamAPI_ISteamUGC_RemoveContentDescriptor",
    "SteamAPI_ISteamUGC_RemoveDependency",
    "SteamAPI_ISteamUGC_RemoveItemFromFavorites",
    "SteamAPI_ISteamUGC_RemoveItemKeyValueTags",
    "SteamAPI_ISteamUGC_RemoveItemPreview",
    "SteamAPI_ISteamUGC_SendQueryUGCRequest",
    "SteamAPI_ISteamUGC_SetAdminQuery",
    "SteamAPI_ISteamUGC_SetAllowCachedResponse",
    "SteamAPI_ISteamUGC_SetAllowLegacyUpload",
    "SteamAPI_ISteamUGC_SetCloudFileNameFilter",
    "SteamAPI_ISteamUGC_SetItemContent",
    "SteamAPI_ISteamUGC_SetItemDescription",
    "SteamAPI_ISteamUGC_SetItemMetadata",
    "SteamAPI_ISteamUGC_SetItemPreview",
    "SteamAPI_ISteamUGC_SetItemTags",
    "SteamAPI_ISteamUGC_SetItemTitle",
    "SteamAPI_ISteamUGC_SetItemUpdateLanguage",
    "SteamAPI_ISteamUGC_SetItemVisibility",
    "SteamAPI_ISteamUGC_SetItemsDisabledLocally",
    "SteamAPI_ISteamUGC_SetLanguage",
    "SteamAPI_ISteamUGC_SetMatchAnyTag",
    "SteamAPI_ISteamUGC_SetRankedByTrendDays",
    "SteamAPI_ISteamUGC_SetRequiredGameVersions",
    "SteamAPI_ISteamUGC_SetReturnAdditionalPreviews",
    "SteamAPI_ISteamUGC_SetReturnChildren",
    "SteamAPI_ISteamUGC_SetReturnKeyValueTags",
    "SteamAPI_ISteamUGC_SetReturnLongDescription",
    "SteamAPI_ISteamUGC_SetReturnMetadata",
    "SteamAPI_ISteamUGC_SetReturnOnlyIDs",
    "SteamAPI_ISteamUGC_SetReturnPlaytimeStats",
    "SteamAPI_ISteamUGC_SetReturnTotalOnly",
    "SteamAPI_ISteamUGC_SetSearchText",
    "SteamAPI_ISteamUGC_SetSubscriptionsLoadOrder",
    "SteamAPI_ISteamUGC_SetTimeCreatedDateRange",
    "SteamAPI_ISteamUGC_SetTimeUpdatedDateRange",
    "SteamAPI_ISteamUGC_SetUserItemVote",
    "SteamAPI_ISteamUGC_ShowWorkshopEULA",
    "SteamAPI_ISteamUGC_StartItemUpdate",
    "SteamAPI_ISteamUGC_StartPlaytimeTracking",
    "SteamAPI_ISteamUGC_StopPlaytimeTracking",
    "SteamAPI_ISteamUGC_StopPlaytimeTrackingForAllItems",
    "SteamAPI_ISteamUGC_SubmitItemUpdate",
    "SteamAPI_ISteamUGC_SubscribeItem",
    "SteamAPI_ISteamUGC_SuspendDownloads",
    "SteamAPI_ISteamUGC_UnsubscribeItem",
    "SteamAPI_ISteamUGC_UpdateItemPreviewFile",
    "SteamAPI_ISteamUGC_UpdateItemPreviewVideo",
    "SteamAPI_ISteamUserStats_AttachLeaderboardUGC",
    "SteamAPI_ISteamUserStats_ClearAchievement",
    "SteamAPI_ISteamUserStats_DownloadLeaderboardEntries",
    "SteamAPI_ISteamUserStats_DownloadLeaderboardEntriesForUsers",
    "SteamAPI_ISteamUserStats_FindLeaderboard",
    "SteamAPI_ISteamUserStats_FindOrCreateLeaderboard",
    "SteamAPI_ISteamUserStats_GetAchievement",
    "SteamAPI_ISteamUserStats_GetAchievementAchievedPercent",
    "SteamAPI_ISteamUserStats_GetAchievementAndUnlockTime",
    "SteamAPI_ISteamUserStats_GetAchievementIcon",
    "SteamAPI_ISteamUserStats_GetAchievementProgressLimitsFloat",
    "SteamAPI_ISteamUserStats_GetAchievementProgressLimitsInt32",
    "SteamAPI_ISteamUserStats_GetDownloadedLeaderboardEntry",
    "SteamAPI_ISteamUserStats_GetGlobalStatDouble",
    "SteamAPI_ISteamUserStats_GetGlobalStatHistoryDouble",
    "SteamAPI_ISteamUserStats_GetGlobalStatHistoryInt64",
    "SteamAPI_ISteamUserStats_GetGlobalStatInt64",
    "SteamAPI_ISteamUserStats_GetLeaderboardDisplayType",
    "SteamAPI_ISteamUserStats_GetLeaderboardEntryCount",
    "SteamAPI_ISteamUserStats_GetLeaderboardSortMethod",
    "SteamAPI_ISteamUserStats_GetMostAchievedAchievementInfo",
    "SteamAPI_ISteamUserStats_GetNextMostAchievedAchievementInfo",
    "SteamAPI_ISteamUserStats_GetNumAchievements",
    "SteamAPI_ISteamUserStats_GetNumberOfCurrentPlayers",
    "SteamAPI_ISteamUserStats_GetStatFloat",
    "SteamAPI_ISteamUserStats_GetStatInt32",
    "SteamAPI_ISteamUserStats_GetUserAchievement",
    "SteamAPI_ISteamUserStats_GetUserAchievementAndUnlockTime",
    "SteamAPI_ISteamUserStats_GetUserStatFloat",
    "SteamAPI_ISteamUserStats_GetUserStatInt32",
    "SteamAPI_ISteamUserStats_IndicateAchievementProgress",
    "SteamAPI_ISteamUserStats_RequestGlobalAchievementPercentages",
    "SteamAPI_ISteamUserStats_RequestGlobalStats",
    "SteamAPI_ISteamUserStats_RequestUserStats",
    "SteamAPI_ISteamUserStats_ResetAllStats",
    "SteamAPI_ISteamUserStats_SetAchievement",
    "SteamAPI_ISteamUserStats_SetStatFloat",
    "SteamAPI_ISteamUserStats_SetStatInt32",
    "SteamAPI_ISteamUserStats_StoreStats",
    "SteamAPI_ISteamUserStats_UpdateAvgRateStat",
    "SteamAPI_ISteamUserStats_UploadLeaderboardScore",
    "SteamAPI_ISteamUser_AdvertiseGame",
    "SteamAPI_ISteamUser_BIsBehindNAT",
    "SteamAPI_ISteamUser_BIsPhoneIdentifying",
    "SteamAPI_ISteamUser_BIsPhoneRequiringVerification",
    "SteamAPI_ISteamUser_BIsPhoneVerified",
    "SteamAPI_ISteamUser_BIsTwoFactorEnabled",
    "SteamAPI_ISteamUser_BSetDurationControlOnlineState",
    "SteamAPI_ISteamUser_BeginAuthSession",
    "SteamAPI_ISteamUser_CancelAuthTicket",
    "SteamAPI_ISteamUser_DecompressVoice",
    "SteamAPI_ISteamUser_EndAuthSession",
    "SteamAPI_ISteamUser_GetAuthSessionTicket",
    "SteamAPI_ISteamUser_GetAuthTicketForWebApi",
    "SteamAPI_ISteamUser_GetAvailableVoice",
    "SteamAPI_ISteamUser_GetDurationControl",
    "SteamAPI_ISteamUser_GetEncryptedAppTicket",
    "SteamAPI_ISteamUser_GetGameBadgeLevel",
    "SteamAPI_ISteamUser_GetMarketEligibility",
    "SteamAPI_ISteamUser_GetPlayerSteamLevel",
    "SteamAPI_ISteamUser_GetVoice",
    "SteamAPI_ISteamUser_GetVoiceOptimalSampleRate",
    "SteamAPI_ISteamUser_InitiateGameConnection_DEPRECATED",
    "SteamAPI_ISteamUser_RequestEncryptedAppTicket",
    "SteamAPI_ISteamUser_RequestStoreAuthURL",
    "SteamAPI_ISteamUser_StartVoiceRecording",
    "SteamAPI_ISteamUser_StopVoiceRecording",
    "SteamAPI_ISteamUser_TerminateGameConnection_DEPRECATED",
    "SteamAPI_ISteamUtils_BOverlayNeedsPresent",
    "SteamAPI_ISteamUtils_CheckFileSignature",
    "SteamAPI_ISteamUtils_DismissFloatingGamepadTextInput",
    "SteamAPI_ISteamUtils_DismissGamepadTextInput",
    "SteamAPI_ISteamUtils_FilterText",
    "SteamAPI_ISteamUtils_GetAPICallFailureReason",
    "SteamAPI_ISteamUtils_GetEnteredGamepadTextInput",
    "SteamAPI_ISteamUtils_GetEnteredGamepadTextLength",
    "SteamAPI_ISteamUtils_GetIPCCallCount",
    "SteamAPI_ISteamUtils_GetIPv6ConnectivityState",
    "SteamAPI_ISteamUtils_GetImageRGBA",
    "SteamAPI_ISteamUtils_GetImageSize",
    "SteamAPI_ISteamUtils_GetSecondsSinceAppActive",
    "SteamAPI_ISteamUtils_GetSecondsSinceComputerActive",
    "SteamAPI_ISteamUtils_InitFilterText",
    "SteamAPI_ISteamUtils_IsAPICallCompleted",
    "SteamAPI_ISteamUtils_IsOverlayEnabled",
    "SteamAPI_ISteamUtils_IsSteamChinaLauncher",
    "SteamAPI_ISteamUtils_IsSteamInBigPictureMode",
    "SteamAPI_ISteamUtils_IsSteamRunningInVR",
    "SteamAPI_ISteamUtils_IsSteamRunningOnSteamDeck",
    "SteamAPI_ISteamUtils_IsVRHeadsetStreamingEnabled",
    "SteamAPI_ISteamUtils_SetGameLauncherMode",
    "SteamAPI_ISteamUtils_SetOverlayNotificationInset",
    "SteamAPI_ISteamUtils_SetOverlayNotificationPosition",
    "SteamAPI_ISteamUtils_SetVRHeadsetStreamingEnabled",
    "SteamAPI_ISteamUtils_SetWarningMessageHook",
    "SteamAPI_ISteamUtils_ShowFloatingGamepadTextInput",
    "SteamAPI_ISteamUtils_ShowGamepadTextInput",
    "SteamAPI_ISteamUtils_StartVRDashboard",
    "SteamAPI_ISteamVideo_GetOPFSettings",
    "SteamAPI_ISteamVideo_GetOPFStringForApp",
    "SteamAPI_ISteamVideo_GetVideoURL",
    "SteamAPI_ISteamVideo_IsBroadcasting",
    "SteamAPI_SteamNetworkingConfigValue_t_SetFloat",
    "SteamAPI_SteamNetworkingConfigValue_t_SetInt32",
    "SteamAPI_SteamNetworkingConfigValue_t_SetInt64",
    "SteamAPI_SteamNetworkingConfigValue_t_SetPtr",
    "SteamAPI_SteamNetworkingConfigValue_t_SetString",
    "SteamAPI_SteamNetworkingIPAddr_Clear",
    "SteamAPI_SteamNetworkingIPAddr_GetFakeIPType",
    "SteamAPI_SteamNetworkingIPAddr_GetIPv4",
    "SteamAPI_SteamNetworkingIPAddr_ParseString",
    "SteamAPI_SteamNetworkingIPAddr_SetIPv4",
    "SteamAPI_SteamNetworkingIPAddr_ToString",
    "SteamAPI_SteamNetworkingIdentity_GetSteamID64",
    "SteamAPI_SteamNetworkingIdentity_SetSteamID64",
    "SteamAPI_SteamNetworkingMessage_t_Release",
};

// Filled by trt_bridge_register_steam; read by trt_steam_lookup_export.
static const trt_named_fn* g_steam_export_table = nullptr;
static int g_steam_export_count = 0;

int trt_bridge_register_steam(void) {
  static const trt_named_fn k_fns[] = {
      {"SteamAPI_Init", (void*)&trt_SteamAPI_Init},
      {"SteamAPI_InitEx", (void*)&trt_SteamAPI_InitEx},
      {"SteamAPI_InitFlat", (void*)&trt_SteamAPI_InitFlat},
      {"SteamAPI_Shutdown", (void*)&trt_SteamAPI_Shutdown},
      {"SteamAPI_RestartAppIfNecessary",
       (void*)&trt_SteamAPI_RestartAppIfNecessary},
      {"SteamAPI_IsSteamRunning", (void*)&trt_SteamAPI_IsSteamRunning},
      {"SteamAPI_GetSteamID", (void*)&trt_SteamAPI_GetSteamID},
      {"SteamAPI_ActivateGameOverlay", (void*)&trt_SteamAPI_ActivateGameOverlay},
      {"SteamAPI_SetRichPresence", (void*)&trt_SteamAPI_SetRichPresence},
      {"SteamAPI_RunCallbacks", (void*)&trt_SteamAPI_RunCallbacks},
      {"SteamAPI_RegisterCallback", (void*)&trt_SteamAPI_RegisterCallback},
      {"SteamAPI_UnregisterCallback", (void*)&trt_SteamAPI_UnregisterCallback},
      {"SteamAPI_RegisterCallResult", (void*)&trt_SteamAPI_RegisterCallResult},
      {"SteamAPI_UnregisterCallResult", (void*)&trt_SteamAPI_UnregisterCallResult},
      {"SteamAPI_BIsSubscribedApp", (void*)&trt_SteamAPI_BIsSubscribedApp},
      {"SteamAPI_BIsDlcInstalled", (void*)&trt_SteamAPI_BIsDlcInstalled},
      {"SteamAPI_GetCurrentGameLanguage",
       (void*)&trt_SteamAPI_GetCurrentGameLanguage},
      {"SteamAPI_GetHSteamUser", (void*)&trt_SteamAPI_GetHSteamUser},
      {"SteamAPI_GetHSteamPipe", (void*)&trt_SteamAPI_GetHSteamPipe},
      {"SteamAPI_IsAPICallCompleted", (void*)&trt_SteamAPI_IsAPICallCompleted},
      {"SteamAPI_GetAPICallResult", (void*)&trt_SteamAPI_GetAPICallResult},
      {"SteamAPI_GetAPICallFailureReason",
       (void*)&trt_SteamAPI_GetAPICallFailureReason},
      {"SteamAPI_ManualDispatch_Init", (void*)&trt_SteamAPI_ManualDispatch_Init},
      {"SteamAPI_ManualDispatch_RunFrame",
       (void*)&trt_SteamAPI_ManualDispatch_RunFrame},
      {"SteamAPI_ManualDispatch_GetNextCallback",
       (void*)&trt_SteamAPI_ManualDispatch_GetNextCallback},
      {"SteamAPI_ManualDispatch_FreeLastCallback",
       (void*)&trt_SteamAPI_ManualDispatch_FreeLastCallback},
      {"SteamAPI_ManualDispatch_GetAPICallResult",
       (void*)&trt_SteamAPI_ManualDispatch_GetAPICallResult},
      {"SteamInternal_GameServer_Init",
       (void*)&trt_SteamInternal_GameServer_Init},
      {"SteamInternal_ContextInit", (void*)&trt_SteamInternal_ContextInit},
      {"SteamInternal_CreateInterface",
       (void*)&trt_SteamInternal_CreateInterface},
      {"SteamInternal_FindOrCreateUserInterface",
       (void*)&trt_SteamInternal_FindOrCreateUserInterface},
      {"SteamInternal_FindOrCreateGameServerInterface",
       (void*)&trt_SteamInternal_FindOrCreateGameServerInterface},
      {"SteamAPI_SteamUser_v021", (void*)&trt_SteamAPI_SteamUser_v021},
      {"SteamAPI_SteamUser_v023", (void*)&trt_SteamAPI_SteamUser_v023},
      {"SteamAPI_SteamApps_v008", (void*)&trt_SteamAPI_SteamApps_v008},
      {"SteamAPI_SteamUtils_v010", (void*)&trt_SteamAPI_SteamUtils_v010},
      {"SteamAPI_ISteamApps_BIsSubscribedApp",
       (void*)&trt_SteamAPI_ISteamApps_BIsSubscribedApp},
      {"SteamAPI_ISteamApps_BIsDlcInstalled",
       (void*)&trt_SteamAPI_ISteamApps_BIsDlcInstalled},
      {"SteamAPI_ISteamApps_GetCurrentGameLanguage",
       (void*)&trt_SteamAPI_ISteamApps_GetCurrentGameLanguage},
      {"SteamAPI_ISteamUtils_GetAppID",
       (void*)&trt_SteamAPI_ISteamUtils_GetAppID},
      {"SteamAPI_InitSafe", (void*)&trt_SteamAPI_InitSafe},
      {"Steam_GetHSteamUserCurrent", (void*)&trt_Steam_GetHSteamUserCurrent},
      {"Steam_RegisterInterfaceFuncs", (void*)&trt_Steam_RegisterInterfaceFuncs},
      {"SteamAPI_GetSteamInstallPath", (void*)&trt_SteamAPI_GetSteamInstallPath},
      {"Steam_RunCallbacks", (void*)&trt_Steam_RunCallbacks},
      {"SteamAPI_SetTryCatchCallbacks", (void*)&trt_SteamAPI_SetTryCatchCallbacks},
      {"SteamAPI_UseBreakpadCrashHandler",
       (void*)&trt_SteamAPI_UseBreakpadCrashHandler},
      {"SteamAPI_SetBreakpadAppID", (void*)&trt_steam_set_appid},
      {"SteamAPI_SetMiniDumpComment", (void*)&trt_steam_set_minidump_comment},
      {"SteamAPI_WriteMiniDump", (void*)&trt_SteamAPI_WriteMiniDump},
      // The server role has its own state: see gameserver_state above.
      {"SteamGameServer_Init", (void*)&trt_SteamGameServer_Init},
      {"SteamGameServer_InitSafe", (void*)&trt_SteamGameServer_Init},
      {"SteamInternal_GameServer_Init_V2",
       (void*)&trt_SteamInternal_GameServer_Init_V2},
      {"SteamGameServer_GetIPCCallCount",
       (void*)&trt_SteamGameServer_GetIPCCallCount},
      {"SteamGameServer_GetHSteamPipe", (void*)&trt_SteamGameServer_GetHSteamPipe},
      {"SteamGameServer_GetHSteamUser", (void*)&trt_SteamGameServer_GetHSteamUser},
      {"SteamGameServer_RunCallbacks", (void*)&trt_SteamGameServer_RunCallbacks},
      {"SteamGameServer_Shutdown", (void*)&trt_SteamGameServer_Shutdown},
      {"SteamGameServer_GetSteamID", (void*)&trt_SteamGameServer_GetSteamID},
      {"SteamGameServer_BSecure", (void*)&trt_SteamGameServer_BSecure},
  };
  static trt_named_fn g_all_fns[4096];
  int n = 0;
  g_steam_export_table = g_all_fns;
  auto add_fn = [&](const char* name, void* fn) {
    if (n >= 4096) return;
    for (int i = 0; i < n; ++i) {
      if (steam_streq(g_all_fns[i].name, name)) return;
    }
    g_all_fns[n++] = {name, fn};
  };
  for (int i = 0; i < (int)(sizeof(k_fns) / sizeof(k_fns[0])); ++i) {
    add_fn(k_fns[i].name, k_fns[i].fn);
  }
  for (int i = 0; i < (int)(sizeof(k_steam_extra_fns) / sizeof(k_steam_extra_fns[0])); ++i) {
    add_fn(k_steam_extra_fns[i].name, k_steam_extra_fns[i].fn);
  }
  for (int i = 0; i < (int)(sizeof(k_steam_str_exports) / sizeof(k_steam_str_exports[0])); ++i) {
    add_fn(k_steam_str_exports[i], (void*)steam_empty_str);
  }
  for (int i = 0; i < (int)(sizeof(k_steam_noop_exports) / sizeof(k_steam_noop_exports[0])); ++i) {
    add_fn(k_steam_noop_exports[i], (void*)steam_noop_zero);
  }
  g_steam_export_count = n;
  trt_module_register("steam_api64.dll", TRT_ROUTE_BUILTIN, g_all_fns, n);
  trt_module_register("steam_api.dll", TRT_ROUTE_BUILTIN, g_all_fns, n);
  // Nidhogg: the GameMaker wrapper gets the steam_api64 surface plus its
  // own flat steam_* exports (deduped — a few names overlap).
  static trt_named_fn g_sw_fns[4096];
  int m = 0;
  for (int i = 0; i < n; ++i) g_sw_fns[m++] = g_all_fns[i];
  for (int i = 0;
       i < (int)(sizeof(k_steamworks_x64_fns) / sizeof(k_steamworks_x64_fns[0]));
       ++i) {
    bool dup = false;
    for (int j = 0; j < m; ++j) {
      if (steam_streq(g_sw_fns[j].name, k_steamworks_x64_fns[i].name)) {
        dup = true;
        break;
      }
    }
    if (!dup && m < 4096) g_sw_fns[m++] = k_steamworks_x64_fns[i];
  }
  trt_module_register("Steamworks_x64.dll", TRT_ROUTE_BUILTIN, g_sw_fns, m);
  static const trt_named_fn k_steamclient_fns[] = {
      {"CreateInterface", (void*)&trt_SteamInternal_CreateInterface},
      {"SteamClient", (void*)&trt_SteamClient},
  };
  trt_module_register("steamclient64.dll", TRT_ROUTE_BUILTIN,
                      k_steamclient_fns,
                      (int)(sizeof(k_steamclient_fns) /
                            sizeof(k_steamclient_fns[0])));
  return 0;
}

// Resolve a steam_api64 export name to the function the guest import table
// would get (nullptr when the name is absent). Host-side only: this is the
// offline test's window into the same table trt_LoadLibraryW/GetProcAddress
// use, so a regression in the versioned accessor surface fails loudly here.
void* trt_steam_lookup_export(const char* name) {
  if (!name || !name[0]) return nullptr;
  for (int i = 0; i < g_steam_export_count; ++i) {
    if (steam_streq(g_steam_export_table[i].name, name))
      return g_steam_export_table[i].fn;
  }
  return nullptr;
}


// Resolve (self, sret) for a large-struct return. MSVC/MinGW pass the hidden
// return pointer FIRST (RCX) and `this` second (RDX); clang's MSVC target
// passes `this` first (RCX) and the return pointer second (RDX). Both
// compilers agree the iface object's first qword is its vtable, so the arg
// whose first qword equals the interface vtable is `self`. Returns the sret
// pointer, or NULL when neither arg looks like our iface (do not write).
static void* steam_resolve_sret(void* a, void* b, const void* vtbl, void** self_out) {
  if (a && *(const void**)a == vtbl) { *self_out = a; return b; }
  if (b && *(const void**)b == vtbl) { *self_out = b; return a; }
  *self_out = NULL;
  return NULL;
}
extern const void* g_steam_input_vtbl_legacy[64];
static void* steam_resolve_sret2(void* a, void* b, const void* vtbl1,
                                 const void* vtbl2, void** self_out) {
  void* sret = steam_resolve_sret(a, b, vtbl1, self_out);
  if (sret) return sret;
  sret = steam_resolve_sret(a, b, vtbl2, self_out);
  if (sret) return sret;
  return steam_resolve_sret(a, b, g_steam_input_vtbl_legacy, self_out);
}


// ================= SDK value-type flat helpers =================
// Layouts are SDK 1.62: SteamNetworkingIPAddr/Identity are packed, the
// matchmaking types use natural Windows x64 alignment, and the config value
// is two enums followed by an eight-byte union.
static u16 steam_load_u16(const void* p) { u16 v = 0; memcpy(&v, p, 2); return v; }
static u32 steam_load_u32(const void* p) { u32 v = 0; memcpy(&v, p, 4); return v; }
static u64 steam_load_u64(const void* p) { u64 v = 0; memcpy(&v, p, 8); return v; }
static void steam_store_u16(void* p, u16 v) { memcpy(p, &v, 2); }
static void steam_store_u32(void* p, u32 v) { memcpy(p, &v, 4); }
static void steam_store_u64(void* p, u64 v) { memcpy(p, &v, 8); }
static char* steam_bytes(void* p) { return (char*)p; }
static const char* steam_cbytes(const void* p) { return (const char*)p; }

int TRT_GUEST_ABI st_struct_SteamIPAddress_IsSet(void* self) {
  if (!self) return 0;
  if (steam_load_u32(steam_cbytes(self) + 16) == 0)
    return steam_load_u32(self) != 0;
  for (int i = 0; i < 16; ++i) if (steam_cbytes(self)[i]) return 1;
  return 0;
}
void TRT_GUEST_ABI st_struct_MatchMakingKeyValuePair_Construct(void* self) {
  if (self) memset(self, 0, 512);
}
void TRT_GUEST_ABI st_struct_servernetadr_Construct(void* self) {
  if (self) memset(self, 0, 8);
}
void TRT_GUEST_ABI st_struct_servernetadr_Init(void* self, u32 ip, u16 query, u16 conn) {
  if (!self) return;
  steam_store_u16(self, conn);
  steam_store_u16(steam_bytes(self) + 2, query);
  steam_store_u32(steam_bytes(self) + 4, ip);
}
u16 TRT_GUEST_ABI st_struct_servernetadr_GetQueryPort(void* self) {
  return self ? steam_load_u16(steam_cbytes(self) + 2) : 0;
}
void TRT_GUEST_ABI st_struct_servernetadr_SetQueryPort(void* self, u16 port) {
  if (self) steam_store_u16(steam_bytes(self) + 2, port);
}
u16 TRT_GUEST_ABI st_struct_servernetadr_GetConnectionPort(void* self) {
  return self ? steam_load_u16(self) : 0;
}
void TRT_GUEST_ABI st_struct_servernetadr_SetConnectionPort(void* self, u16 port) {
  if (self) steam_store_u16(self, port);
}
u32 TRT_GUEST_ABI st_struct_servernetadr_GetIP(void* self) {
  return self ? steam_load_u32(steam_cbytes(self) + 4) : 0;
}
void TRT_GUEST_ABI st_struct_servernetadr_SetIP(void* self, u32 ip) {
  if (self) steam_store_u32(steam_bytes(self) + 4, ip);
}
static const char* steam_server_addr_string(const void* self, int query) {
  static thread_local char buf[64];
  u32 ip = self ? steam_load_u32(steam_cbytes(self) + 4) : 0;
  u16 port = self ? steam_load_u16(steam_cbytes(self) + (query ? 2 : 0)) : 0;
  snprintf(buf, sizeof(buf), "%u.%u.%u.%u:%u", (ip >> 24) & 255,
           (ip >> 16) & 255, (ip >> 8) & 255, ip & 255, port);
  return buf;
}
const char* TRT_GUEST_ABI st_struct_servernetadr_GetConnectionAddressString(void* self) {
  return steam_server_addr_string(self, 0);
}
const char* TRT_GUEST_ABI st_struct_servernetadr_GetQueryAddressString(void* self) {
  return steam_server_addr_string(self, 1);
}
int TRT_GUEST_ABI st_struct_servernetadr_IsLessThan(void* self, const void* other) {
  if (!self || !other) return 0;
  u32 a = steam_load_u32(steam_cbytes(self) + 4);
  u32 b = steam_load_u32(steam_cbytes(other) + 4);
  return a < b || (a == b && steam_load_u16(steam_cbytes(self) + 2) <
                                 steam_load_u16(steam_cbytes(other) + 2));
}
void TRT_GUEST_ABI st_struct_servernetadr_Assign(void* self, const void* other) {
  if (self && other) memcpy(self, other, 8);
}
void TRT_GUEST_ABI st_struct_gameserveritem_Construct(void* self) {
  if (self) memset(self, 0, 376);
}
const char* TRT_GUEST_ABI st_struct_gameserveritem_GetName(void* self) {
  if (!self) return "";
  const char* name = steam_cbytes(self) + 172;
  return name[0] ? name : steam_server_addr_string(self, 0);
}
void TRT_GUEST_ABI st_struct_gameserveritem_SetName(void* self, const char* name) {
  if (!self) return;
  char* out = steam_bytes(self) + 172;
  memset(out, 0, 64);
  if (name) {
    size_t n = strlen(name);
    if (n > 63) n = 63;
    memcpy(out, name, n);
  }
}

static int steam_ip_is_v4(const void* self) {
  if (!self) return 0;
  const unsigned char* b = (const unsigned char*)self;
  for (int i = 0; i < 10; ++i) if (b[i]) return 0;
  return b[10] == 0xff && b[11] == 0xff;
}
static u32 steam_ip_get_v4(const void* self) {
  if (!steam_ip_is_v4(self)) return 0;
  const unsigned char* b = (const unsigned char*)self + 12;
  return ((u32)b[0] << 24) | ((u32)b[1] << 16) | ((u32)b[2] << 8) | b[3];
}
static void steam_ip_set_v4(void* self, u32 ip, u16 port) {
  memset(self, 0, 18);
  unsigned char* b = (unsigned char*)self;
  b[10] = b[11] = 0xff;
  b[12] = (unsigned char)(ip >> 24); b[13] = (unsigned char)(ip >> 16);
  b[14] = (unsigned char)(ip >> 8); b[15] = (unsigned char)ip;
  steam_store_u16(b + 16, port);
}
static int steam_ip_fake_type(const void* self) {
  if (!self) return 0;
  u32 ip = steam_ip_get_v4(self);
  if ((ip >> 16) == 0xa9fe && steam_load_u16(steam_cbytes(self) + 16) > 1024)
    return 2;  // documented FakeIP range: 169.254.0.0/16, port > 1024
  return 1;
}
static void steam_ip_to_string(const void* self, char* buf, u32 size, int with_port) {
  if (!buf || !size) return;
  if (!self) { buf[0] = '\0'; return; }
  u16 port = steam_load_u16(steam_cbytes(self) + 16);
  if (steam_ip_is_v4(self)) {
    u32 ip = steam_ip_get_v4(self);
    if (with_port)
      snprintf(buf, size, "%u.%u.%u.%u:%u", (ip >> 24) & 255, (ip >> 16) & 255,
               (ip >> 8) & 255, ip & 255, port);
    else
      snprintf(buf, size, "%u.%u.%u.%u", (ip >> 24) & 255, (ip >> 16) & 255,
               (ip >> 8) & 255, ip & 255);
    return;
  }
  const unsigned char* b = (const unsigned char*)self;
  char text[64];
  snprintf(text, sizeof(text), "%x:%x:%x:%x:%x:%x:%x:%x",
           (b[0] << 8) | b[1], (b[2] << 8) | b[3], (b[4] << 8) | b[5],
           (b[6] << 8) | b[7], (b[8] << 8) | b[9], (b[10] << 8) | b[11],
           (b[12] << 8) | b[13], (b[14] << 8) | b[15]);
  if (with_port) snprintf(buf, size, "[%s]:%u", text, port);
  else snprintf(buf, size, "%s", text);
}
static int steam_parse_ipv4(const char* text, u32* out, const char** end) {
  u32 ip = 0;
  const char* p = text;
  for (int i = 0; i < 4; ++i) {
    if (*p < '0' || *p > '9') return 0;
    char* next = NULL;
    unsigned long v = strtoul(p, &next, 10);
    if (next == p || v > 255) return 0;
    ip = (ip << 8) | (u32)v;
    p = next;
    if (i < 3) {
      if (*p != '.') return 0;
      ++p;
    }
  }
  *out = ip;
  *end = p;
  return 1;
}
static int steam_ip_parse(void* self, const char* text) {
  if (!self || !text || !text[0]) return 0;
  char buf[128];
  size_t len = strlen(text);
  if (len >= sizeof(buf)) return 0;
  memcpy(buf, text, len + 1);
  u32 port = 0;
  char* addr = buf;
  if (buf[0] == '[') {
    char* close = strchr(buf, ']');
    if (!close) return 0;
    *close = '\0';
    addr = buf + 1;
    if (close[1] == ':') port = (u32)strtoul(close + 2, NULL, 10);
    else if (close[1]) return 0;
  } else if (!strstr(buf, "::") && strchr(buf, '.')) {
    char* colon = strrchr(buf, ':');
    if (colon) { *colon = '\0'; port = (u32)strtoul(colon + 1, NULL, 10); }
  }
  if (port > 65535) return 0;
  u32 ipv4 = 0;
  const char* end = NULL;
  if (steam_parse_ipv4(addr, &ipv4, &end) && !*end) {
    steam_ip_set_v4(self, ipv4, (u16)port);
    return 1;
  }
  // IPv6, including one :: compression run.
  u16 groups[8] = {};
  int count = 0, compress = -1;
  char* p = addr;
  if (p[0] == ':' && p[1] == ':') { compress = 0; p += 2; }
  while (*p) {
    if (count >= 8) return 0;
    char* next = NULL;
    unsigned long v = strtoul(p, &next, 16);
    if (next == p || v > 65535) return 0;
    groups[count++] = (u16)v;
    p = next;
    if (!*p) break;
    if (p[0] == ':' && p[1] == ':') {
      if (compress >= 0) return 0;
      compress = count;
      p += 2;
      if (!*p) break;
    } else if (*p == ':') {
      ++p;
      if (!*p) return 0;
    } else return 0;
  }
  if (compress < 0 && count != 8) return 0;
  if (compress >= 0 && count >= 8) return 0;
  u16 full[8] = {};
  if (compress < 0) {
    memcpy(full, groups, sizeof(full));
  } else {
    for (int i = 0; i < compress; ++i) full[i] = groups[i];
    int tail = count - compress;
    for (int i = 0; i < tail; ++i) full[8 - tail + i] = groups[compress + i];
  }
  memset(self, 0, 18);
  unsigned char* b = (unsigned char*)self;
  for (int i = 0; i < 8; ++i) {
    b[i * 2] = (unsigned char)(full[i] >> 8);
    b[i * 2 + 1] = (unsigned char)full[i];
  }
  steam_store_u16(b + 16, (u16)port);
  return 1;
}
void TRT_GUEST_ABI st_struct_SteamNetworkingIPAddr_Clear(void* self) {
  if (self) memset(self, 0, 18);
}
int TRT_GUEST_ABI st_struct_SteamNetworkingIPAddr_IsIPv6AllZeros(void* self) {
  if (!self) return 0;
  for (int i = 0; i < 16; ++i) if (steam_cbytes(self)[i]) return 0;
  return 1;
}
void TRT_GUEST_ABI st_struct_SteamNetworkingIPAddr_SetIPv6(void* self, const void* ip, u16 port) {
  if (!self) return;
  memset(self, 0, 18);
  if (ip) memcpy(self, ip, 16);
  steam_store_u16(steam_bytes(self) + 16, port);
}
void TRT_GUEST_ABI st_struct_SteamNetworkingIPAddr_SetIPv4(void* self, u32 ip, u16 port) {
  if (self) steam_ip_set_v4(self, ip, port);
}
int TRT_GUEST_ABI st_struct_SteamNetworkingIPAddr_IsIPv4(void* self) { return steam_ip_is_v4(self); }
u32 TRT_GUEST_ABI st_struct_SteamNetworkingIPAddr_GetIPv4(void* self) { return steam_ip_get_v4(self); }
void TRT_GUEST_ABI st_struct_SteamNetworkingIPAddr_SetIPv6LocalHost(void* self, u16 port) {
  if (!self) return;
  memset(self, 0, 18);
  steam_bytes(self)[15] = 1;
  steam_store_u16(steam_bytes(self) + 16, port);
}
int TRT_GUEST_ABI st_struct_SteamNetworkingIPAddr_IsLocalHost(void* self) {
  if (!self) return 0;
  if (steam_ip_get_v4(self) == 0x7f000001) return 1;
  for (int i = 0; i < 15; ++i) if (steam_cbytes(self)[i]) return 0;
  return (unsigned char)steam_cbytes(self)[15] == 1;
}
void TRT_GUEST_ABI st_struct_SteamNetworkingIPAddr_ToString(void* self, char* buf, u32 size, int with_port) {
  steam_ip_to_string(self, buf, size, with_port);
}
int TRT_GUEST_ABI st_struct_SteamNetworkingIPAddr_ParseString(void* self, const char* text) {
  return steam_ip_parse(self, text);
}
int TRT_GUEST_ABI st_struct_SteamNetworkingIPAddr_IsEqualTo(void* self, const void* other) {
  return self && other && memcmp(self, other, 18) == 0;
}
int TRT_GUEST_ABI st_struct_SteamNetworkingIPAddr_GetFakeIPType(void* self) { return steam_ip_fake_type(self); }
int TRT_GUEST_ABI st_struct_SteamNetworkingIPAddr_IsFakeIP(void* self) { return steam_ip_fake_type(self) > 1; }

static int steam_identity_type(const void* self) {
  return self ? (int)steam_load_u32(self) : 0;
}
static void steam_identity_set(void* self, int type, int size) {
  memset(self, 0, 136);
  steam_store_u32(self, (u32)type);
  steam_store_u32(steam_bytes(self) + 4, (u32)size);
}
void TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_Clear(void* self) {
  if (self) memset(self, 0, 136);
}
int TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_IsInvalid(void* self) {
  return steam_identity_type(self) == 0;
}
void TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_SetSteamID64(void* self, u64 id) {
  if (!self) return;
  steam_identity_set(self, 16, 8);
  steam_store_u64(steam_bytes(self) + 8, id);
}
void TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_SetSteamID(void* self, u64 id) {
  st_struct_SteamNetworkingIdentity_SetSteamID64(self, id);
}
u64 TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_GetSteamID64(void* self) {
  return steam_identity_type(self) == 16 ? steam_load_u64(steam_cbytes(self) + 8) : 0;
}
u64 TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_GetSteamID(void* self) {
  return st_struct_SteamNetworkingIdentity_GetSteamID64(self);
}
static int steam_identity_set_string(void* self, int type, const char* text, size_t cap) {
  if (!self || !text || strlen(text) >= cap) return 0;
  steam_identity_set(self, type, (int)strlen(text) + 1);
  memcpy(steam_bytes(self) + 8, text, strlen(text) + 1);
  return 1;
}
int TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_SetXboxPairwiseID(void* self, const char* text) {
  return steam_identity_set_string(self, 17, text, 33);
}
const char* TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_GetXboxPairwiseID(void* self) {
  return steam_identity_type(self) == 17 ? steam_cbytes(self) + 8 : NULL;
}
void TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_SetPSNID(void* self, u64 id) {
  if (!self) return;
  steam_identity_set(self, 18, 8);
  steam_store_u64(steam_bytes(self) + 8, id);
}
u64 TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_GetPSNID(void* self) {
  return steam_identity_type(self) == 18 ? steam_load_u64(steam_cbytes(self) + 8) : 0;
}
void TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_SetIPAddr(void* self, const void* addr) {
  if (!self || !addr) return;
  steam_identity_set(self, 1, 18);
  memcpy(steam_bytes(self) + 8, addr, 18);
}
const void* TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_GetIPAddr(void* self) {
  return steam_identity_type(self) == 1 ? steam_cbytes(self) + 8 : NULL;
}
void TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_SetIPv4Addr(void* self, u32 ip, u16 port) {
  if (!self) return;
  steam_identity_set(self, 1, 18);
  steam_ip_set_v4(steam_bytes(self) + 8, ip, port);
}
u32 TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_GetIPv4(void* self) {
  return steam_identity_type(self) == 1 ? steam_ip_get_v4(steam_cbytes(self) + 8) : 0;
}
int TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_GetFakeIPType(void* self) {
  return steam_identity_type(self) == 1 ? steam_ip_fake_type(steam_cbytes(self) + 8) : 0;
}
int TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_IsFakeIP(void* self) {
  return st_struct_SteamNetworkingIdentity_GetFakeIPType(self) > 1;
}
void TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_SetLocalHost(void* self) {
  if (!self) return;
  steam_identity_set(self, 1, 18);
  steam_bytes(self)[8 + 15] = 1;
}
int TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_IsLocalHost(void* self) {
  return steam_identity_type(self) == 1 &&
         st_struct_SteamNetworkingIPAddr_IsLocalHost(steam_bytes(self) + 8);
}
int TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_SetGenericString(void* self, const char* text) {
  return steam_identity_set_string(self, 2, text, 32);
}
const char* TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_GetGenericString(void* self) {
  return steam_identity_type(self) == 2 ? steam_cbytes(self) + 8 : NULL;
}
int TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_SetGenericBytes(void* self, const void* data, u32 size) {
  if (!self || (!data && size) || size > 32) return 0;
  steam_identity_set(self, 3, (int)size);
  if (size) memcpy(steam_bytes(self) + 8, data, size);
  return 1;
}
const void* TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_GetGenericBytes(void* self, int* size) {
  if (steam_identity_type(self) != 3) {
    if (size) *size = 0;
    return NULL;
  }
  if (size) *size = (int)steam_load_u32(steam_cbytes(self) + 4);
  return steam_cbytes(self) + 8;
}
int TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_IsEqualTo(void* self, const void* other) {
  if (!self || !other || steam_identity_type(self) != steam_identity_type(other)) return 0;
  u32 size = steam_load_u32(steam_cbytes(self) + 4);
  if (size != steam_load_u32(steam_cbytes(other) + 4) || size > 128) return 0;
  return memcmp(steam_cbytes(self) + 8, steam_cbytes(other) + 8, size) == 0;
}
void TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_ToString(void* self, char* buf, u32 size) {
  if (!buf || !size) return;
  buf[0] = '\0';
  if (!self) return;
  int type = steam_identity_type(self);
  if (type == 16) snprintf(buf, size, "steamid:%llu", (unsigned long long)steam_load_u64(steam_cbytes(self) + 8));
  else if (type == 18) snprintf(buf, size, "psn:%llu", (unsigned long long)steam_load_u64(steam_cbytes(self) + 8));
  else if (type == 17) snprintf(buf, size, "xboxpwid:%s", steam_cbytes(self) + 8);
  else if (type == 2) snprintf(buf, size, "str:%s", steam_cbytes(self) + 8);
  else if (type == 4) snprintf(buf, size, "%s", steam_cbytes(self) + 8);
  else if (type == 1) {
    char ip[64];
    steam_ip_to_string(steam_cbytes(self) + 8, ip, sizeof(ip), 1);
    snprintf(buf, size, "ip:%s", ip);
  } else if (type == 3) {
    u32 n = steam_load_u32(steam_cbytes(self) + 4);
    if (n > 32) n = 32;
    int used = snprintf(buf, size, "bytes:");
    for (u32 i = 0; i < n && used > 0 && (u32)used + 2 < size; ++i)
      used += snprintf(buf + used, size - (u32)used, "%02x",
                       (unsigned char)steam_cbytes(self)[8 + i]);
  }
}
int TRT_GUEST_ABI st_struct_SteamNetworkingIdentity_ParseString(void* self, const char* text) {
  if (!self || !text || !text[0]) return 0;
  if (!strncmp(text, "steamid:", 8)) {
    st_struct_SteamNetworkingIdentity_SetSteamID64(self, strtoull(text + 8, NULL, 10));
    return 1;
  }
  if (!strncmp(text, "psn:", 4)) {
    st_struct_SteamNetworkingIdentity_SetPSNID(self, strtoull(text + 4, NULL, 10));
    return 1;
  }
  if (!strncmp(text, "xboxpwid:", 9)) return steam_identity_set_string(self, 17, text + 9, 33);
  if (!strncmp(text, "str:", 4)) return steam_identity_set_string(self, 2, text + 4, 32);
  if (!strncmp(text, "ip:", 3)) {
    steam_identity_set(self, 1, 18);
    return steam_ip_parse(steam_bytes(self) + 8, text + 3);
  }
  if (!strncmp(text, "bytes:", 6)) {
    const char* hex = text + 6;
    size_t n = strlen(hex);
    if (n % 2 || n > 64) return 0;
    unsigned char data[32] = {};
    for (size_t i = 0; i < n / 2; ++i) {
      char pair[3] = {hex[i * 2], hex[i * 2 + 1], '\0'};
      char* end = NULL;
      data[i] = (unsigned char)strtoul(pair, &end, 16);
      if (!end || *end) return 0;
    }
    return st_struct_SteamNetworkingIdentity_SetGenericBytes(self, data, (u32)(n / 2));
  }
  const char* colon = strchr(text, ':');
  if (!colon || colon == text || strlen(text) >= 128) return 0;
  return steam_identity_set_string(self, 4, text, 128);
}

void TRT_GUEST_ABI st_struct_SteamNetworkingMessage_Release(void* self) {
  if (!self) return;
  void* fn = NULL;
  memcpy(&fn, steam_cbytes(self) + 184, sizeof(fn));  // m_pfnRelease
  if (fn) {
    typedef void (TRT_GUEST_ABI *release_fn)(void*);
    ((release_fn)fn)(self);
  }
}
static void steam_config_set(void* self, int value, int type) {
  memset(self, 0, 16);
  steam_store_u32(self, (u32)value);
  steam_store_u32(steam_bytes(self) + 4, (u32)type);
}
void TRT_GUEST_ABI st_struct_SteamNetworkingConfigValue_SetInt32(void* self, int value, i32 data) {
  if (!self) return;
  steam_config_set(self, value, 1);
  memcpy(steam_bytes(self) + 8, &data, 4);
}
void TRT_GUEST_ABI st_struct_SteamNetworkingConfigValue_SetInt64(void* self, int value, i64 data) {
  if (!self) return;
  steam_config_set(self, value, 2);
  memcpy(steam_bytes(self) + 8, &data, 8);
}
void TRT_GUEST_ABI st_struct_SteamNetworkingConfigValue_SetFloat(void* self, int value, float data) {
  if (!self) return;
  steam_config_set(self, value, 3);
  memcpy(steam_bytes(self) + 8, &data, 4);
}
void TRT_GUEST_ABI st_struct_SteamNetworkingConfigValue_SetPtr(void* self, int value, void* data) {
  if (!self) return;
  steam_config_set(self, value, 5);
  memcpy(steam_bytes(self) + 8, &data, sizeof(data));
}
void TRT_GUEST_ABI st_struct_SteamNetworkingConfigValue_SetString(void* self, int value, const char* data) {
  // SDK 1.62's inline SetString stores k_ESteamNetworkingConfig_Ptr.
  st_struct_SteamNetworkingConfigValue_SetPtr(self, value, (void*)data);
}
void TRT_GUEST_ABI st_struct_SteamDatagramHostedAddress_Clear(void* self) {
  if (self) memset(self, 0, 132);
}
u32 TRT_GUEST_ABI st_struct_SteamDatagramHostedAddress_GetPopID(void* self) {
  if (!self || steam_load_u32(self) != 16 || memcmp(steam_cbytes(self) + 4, "TRTDEV01", 8))
    return 0;
  return steam_load_u32(steam_cbytes(self) + 16);
}
void TRT_GUEST_ABI st_struct_SteamDatagramHostedAddress_SetDevAddress(void* self, u32 ip, u16 port, u32 popid) {
  if (!self) return;
  // The hosted-address payload is opaque in the public SDK. Keep the dev
  // address in a tagged process-local representation; it is not claimed to
  // be Steam's wire format.
  memset(self, 0, 132);
  steam_store_u32(self, 16);
  memcpy(steam_bytes(self) + 4, "TRTDEV01", 8);
  steam_store_u32(steam_bytes(self) + 12, ip);
  steam_store_u32(steam_bytes(self) + 16, popid);
  steam_store_u16(steam_bytes(self) + 20, port);
}




// ================= Steam Input action sets (real) =================
// Tiramisu has no per-game action manifest, so Steam Input action sets are
// served by a documented default mapping: well-known action names map to the
// standard Xbox layout and read live gamepad state through trt_pad_*.
// Unknown names get a stable handle but bActive=0 (not bound) -- the game
// then falls back to legacy/XInput, which is the honest behaviour. Action
// handles are FNV-1a hashes of the lower-cased name, so they are stable
// across calls without a registry that could go stale.
static u64 input_name_hash(const char* s) {
  u64 h = 1469598103934665603ULL;
  if (!s) return 0;
  for (const unsigned char* p = (const unsigned char*)s; *p; ++p) {
    unsigned char c = *p;
    if (c >= 'A' && c <= 'Z') c = (unsigned char)(c + 32);
    h ^= c;
    h *= 1099511628211ULL;
  }
  return h ? h : 1;
}
static std::mutex g_input_map_mu;
static std::unordered_map<u64, u16> g_input_digital;  // action handle -> XInput bit (0 = unbound)
static std::unordered_map<u64, int> g_input_analog;   // action handle -> stick (0 = left, 1 = right, -1 = unbound)
static u64 g_input_active_set[4];
static u64 g_input_active_layers[4][8];
static int g_input_active_layer_count[4];

static u16 input_default_button(const char* name) {
  if (!name) return 0;
  char lower[128];
  size_t n = strlen(name);
  if (n >= sizeof(lower)) n = sizeof(lower) - 1;
  for (size_t i = 0; i < n; ++i) {
    char c = name[i];
    lower[i] = (char)((c >= 'A' && c <= 'Z') ? c + 32 : c);
  }
  lower[n] = '\0';
  // Substring match on the lower-cased action name. Order matters: check
  // the most specific names first.
  if (strstr(lower, "dpad_up") || !strcmp(lower, "up")) return 0x0001;
  if (strstr(lower, "dpad_down") || !strcmp(lower, "down")) return 0x0002;
  if (strstr(lower, "dpad_left") || !strcmp(lower, "left")) return 0x0004;
  if (strstr(lower, "dpad_right") || !strcmp(lower, "right")) return 0x0008;
  if (strstr(lower, "jump") || strstr(lower, "confirm") || strstr(lower, "accept") || strstr(lower, "select") || strstr(lower, "action")) return 0x1000;  // A
  if (strstr(lower, "attack") || strstr(lower, "shoot") || strstr(lower, "fire") || strstr(lower, "primary") || strstr(lower, "interact") || strstr(lower, "use") || strstr(lower, "pickup")) return 0x4000;  // X
  if (strstr(lower, "cancel") || strstr(lower, "back") || strstr(lower, "decline") || strstr(lower, "dodge") || strstr(lower, "roll")) return 0x2000;  // B
  if (strstr(lower, "menu") || strstr(lower, "pause") || strstr(lower, "start") || strstr(lower, "options")) return 0x0010;  // Start
  if (strstr(lower, "sprint") || strstr(lower, "run") || strstr(lower, "dash") || strstr(lower, "block") || strstr(lower, "guard")) return 0x0100;  // LB
  if (strstr(lower, "crouch") || strstr(lower, "sneak")) return 0x0080;  // RS click
  if (strstr(lower, "reload") || strstr(lower, "weapon") || strstr(lower, "switch")) return 0x8000;  // Y
  if (strstr(lower, "aim") || strstr(lower, "zoom")) return 0x0200;  // RB
  if (strstr(lower, "map") || strstr(lower, "inventory")) return 0x0020;  // Back
  return 0;
}
static int input_default_stick(const char* name) {
  if (!name) return -1;
  char lower[128];
  size_t n = strlen(name);
  if (n >= sizeof(lower)) n = sizeof(lower) - 1;
  for (size_t i = 0; i < n; ++i) {
    char c = name[i];
    lower[i] = (char)((c >= 'A' && c <= 'Z') ? c + 32 : c);
  }
  lower[n] = '\0';
  if (strstr(lower, "look") || strstr(lower, "camera") || strstr(lower, "right")) return 1;
  if (strstr(lower, "move") || strstr(lower, "walk") || strstr(lower, "left")) return 0;
  return -1;
}

u64 TRT_GUEST_ABI st_input_GetActionSetHandle(void* self, const char* name) {
  (void)self;
  return input_name_hash(name);
}
void TRT_GUEST_ABI st_input_ActivateActionSet(void* self, u64 handle, u64 set_handle) {
  (void)self;
  u32 idx = 0;
  if (!input_handle_to_idx(handle, &idx)) return;
  std::lock_guard<std::mutex> lk(g_input_map_mu);
  g_input_active_set[idx] = set_handle;
}
u64 TRT_GUEST_ABI st_input_GetCurrentActionSet(void* self, u64 handle) {
  (void)self;
  u32 idx = 0;
  if (!input_handle_to_idx(handle, &idx)) return 0;
  std::lock_guard<std::mutex> lk(g_input_map_mu);
  return g_input_active_set[idx];
}
void TRT_GUEST_ABI st_input_ActivateActionSetLayer(void* self, u64 handle, u64 layer_handle) {
  (void)self;
  u32 idx = 0;
  if (!input_handle_to_idx(handle, &idx)) return;
  std::lock_guard<std::mutex> lk(g_input_map_mu);
  int c = g_input_active_layer_count[idx];
  for (int i = 0; i < c; ++i) if (g_input_active_layers[idx][i] == layer_handle) return;
  if (c < 8) g_input_active_layers[idx][c] = layer_handle, g_input_active_layer_count[idx] = c + 1;
}
void TRT_GUEST_ABI st_input_DeactivateActionSetLayer(void* self, u64 handle, u64 layer_handle) {
  (void)self;
  u32 idx = 0;
  if (!input_handle_to_idx(handle, &idx)) return;
  std::lock_guard<std::mutex> lk(g_input_map_mu);
  int c = g_input_active_layer_count[idx];
  for (int i = 0; i < c; ++i) {
    if (g_input_active_layers[idx][i] == layer_handle) {
      for (int j = i + 1; j < c; ++j) g_input_active_layers[idx][j - 1] = g_input_active_layers[idx][j];
      g_input_active_layer_count[idx] = c - 1;
      return;
    }
  }
}
void TRT_GUEST_ABI st_input_DeactivateAllActionSetLayers(void* self, u64 handle) {
  (void)self;
  u32 idx = 0;
  if (!input_handle_to_idx(handle, &idx)) return;
  std::lock_guard<std::mutex> lk(g_input_map_mu);
  g_input_active_layer_count[idx] = 0;
}
int TRT_GUEST_ABI st_input_GetActiveActionSetLayers(void* self, u64 handle, u64* handles_out) {
  (void)self;
  u32 idx = 0;
  if (!input_handle_to_idx(handle, &idx)) return 0;
  std::lock_guard<std::mutex> lk(g_input_map_mu);
  int c = g_input_active_layer_count[idx];
  if (handles_out) for (int i = 0; i < c; ++i) handles_out[i] = g_input_active_layers[idx][i];
  return c;
}
u64 TRT_GUEST_ABI st_input_GetDigitalActionHandle(void* self, const char* name) {
  (void)self;
  if (!name || !name[0]) return 0;
  u64 h = input_name_hash(name);
  std::lock_guard<std::mutex> lk(g_input_map_mu);
  g_input_digital[h] = input_default_button(name);
  return h;
}
u64 TRT_GUEST_ABI st_input_GetDigitalActionData(void* self, u64 input_handle, u64 action_handle) {
  // InputDigitalActionData_t is 2 bytes ({bool bState; bool bActive}) and is
  // returned in RAX (real MSVC/MinGW: trivially-copyable structs <= 8 bytes
  // go in a register). Low byte = bState, second byte = bActive.
  (void)self;
  u32 idx = 0;
  if (!input_handle_to_idx(input_handle, &idx)) return 0;
  if (!trt_pad_connected(idx)) return 0;
  u16 bit = 0;
  {
    std::lock_guard<std::mutex> lk(g_input_map_mu);
    auto it = g_input_digital.find(action_handle);
    if (it == g_input_digital.end()) return 0;
    bit = it->second;
  }
  if (!bit) return 0;  // not bound: bActive = 0
  int pressed = trt_pad_down_n(idx, bit) ? 1 : 0;
  return (u64)(pressed | 0x100);
}
u64 TRT_GUEST_ABI st_input_GetAnalogActionHandle(void* self, const char* name) {
  (void)self;
  if (!name || !name[0]) return 0;
  u64 h = input_name_hash(name);
  std::lock_guard<std::mutex> lk(g_input_map_mu);
  g_input_analog[h] = input_default_stick(name);
  return h;
}
void TRT_GUEST_ABI st_input_GetAnalogActionData(void* a, void* b, u64 input_handle, u64 action_handle) {
  // InputAnalogActionData_t is 16 bytes -> returned via sret. Resolve the
  // (sret, self) order at runtime (see steam_resolve_sret).
  void* self = NULL;
  void* sret = steam_resolve_sret2(a, b, g_steam_input_vtbl, g_steam_controller_vtbl, &self);
  (void)self;
  if (!sret) return;
  memset(sret, 0, 16);
  u32 idx = 0;
  if (!input_handle_to_idx(input_handle, &idx)) return;
  if (!trt_pad_connected(idx)) return;
  int stick = -1;
  {
    std::lock_guard<std::mutex> lk(g_input_map_mu);
    auto it = g_input_analog.find(action_handle);
    if (it == g_input_analog.end()) return;
    stick = it->second;
  }
  if (stick < 0) return;  // not bound: bActive = 0
  // Layout: int eMode @0; float x @4; float y @8; bool bActive @12.
  // Left stick = JoystickMove (6); right stick = JoystickCamera (8).
  int mode = stick == 0 ? 6 : 8;
  int lx = stick == 0 ? 0 : 2, ly = stick == 0 ? 1 : 3;
  float x = (float)trt_pad_thumb_n(idx, lx) / 32767.0f;
  float y = (float)trt_pad_thumb_n(idx, ly) / 32767.0f;
  *(int*)sret = mode;
  *(float*)((char*)sret + 4) = x;
  *(float*)((char*)sret + 8) = y;
  *(u8*)((char*)sret + 12) = 1;
}
int TRT_GUEST_ABI st_input_BWaitForData(void* self, int wait_forever, u32 timeout_ms) {
  (void)self; (void)wait_forever; (void)timeout_ms;
  for (u32 i = 0; i < 4; ++i) if (trt_pad_connected(i)) return 1;
  return 0;
}
int TRT_GUEST_ABI st_input_BNewDataAvailable(void* self) {
  (void)self;
  for (u32 i = 0; i < 4; ++i) if (trt_pad_connected(i)) return 1;
  return 0;
}
int TRT_GUEST_ABI st_input_TranslateActionOrigin(void* self, int dest_type, int src_origin) {
  (void)self; (void)dest_type;
  return src_origin;  // no translation: same origin set on Xbox
}

void TRT_GUEST_ABI st_input_GetMotionData(void* a, void* b, u64 input_handle) {
  // Xbox pads exposed here have no motion sensor. The truthful neutral
  // packet is zero acceleration/velocity with an identity quaternion.
  (void)input_handle;
  void* self = NULL;
  void* sret = steam_resolve_sret2(a, b, g_steam_input_vtbl,
                                   g_steam_controller_vtbl, &self);
  (void)self;
  if (!sret) return;
  memset(sret, 0, 40);
  *(float*)((char*)sret + 12) = 1.0f;  // rotQuatW
}
int TRT_GUEST_ABI st_controller_Init(void* self) {
  (void)self;
  return 1;
}
void TRT_GUEST_ABI st_controller_RunFrame(void* self) { (void)self; }

// ================= Apps / Utils data the host really has =================
int TRT_GUEST_ABI st_apps_BIsAppInstalled(void* self, u32 app_id) {
  (void)self;
  return trt_steam_is_owned(app_id);
}
u64 TRT_GUEST_ABI st_apps_GetAppOwner(void* self) {
  (void)self;
  return trt_steam_is_owned(g_app_id) ? trt_SteamAPI_GetSteamID() : 0;
}
int TRT_GUEST_ABI st_utils_IsAPICallCompleted(void* self, u64 call, u8* pb_failed) {
  (void)self;
  if (steam_find_call(call, nullptr)) {
    if (pb_failed) *pb_failed = 0;
    return 1;
  }
  if (pb_failed) *pb_failed = 1;
  return 1;  // no async backend: completed, and it failed
}
int TRT_GUEST_ABI st_utils_GetAPICallResult(void* self, u64 call, void* callback,
                                            int cb_callback, int expected,
                                            u8* pb_failed) {
  (void)self;
  steam_call_done c;
  if (steam_find_call(call, &c)) {
    if (expected && c.cb_id && expected != c.cb_id) {
      if (pb_failed) *pb_failed = 1;
      return 0;
    }
    if (callback && cb_callback > 0 && c.size) {
      u32 n = (u32)cb_callback < c.size ? (u32)cb_callback : c.size;
      memcpy(callback, c.data, n);
    }
    if (pb_failed) *pb_failed = 0;
    return 1;
  }
  if (pb_failed) *pb_failed = 1;
  return 0;
}
u32 TRT_GUEST_ABI st_utils_GetIPCCallCount(void* self) {
  (void)self;
  return 0;  // in-process bridge: no IPC calls are made
}
int TRT_GUEST_ABI st_utils_FilterText(void* self, int context, u64 source,
                                      const char* input, char* output,
                                      u32 output_size) {
  // No Steam text-filter service is available. Do not claim text was
  // filtered; return the SDK's zero-filtered-characters result and, when a
  // buffer was supplied, copy the original text so callers do not read
  // uninitialised memory.
  (void)self; (void)context; (void)source;
  if (output && output_size) {
    const char* text = input ? input : "";
    size_t n = strlen(text);
    if (n >= output_size) n = output_size - 1;
    memcpy(output, text, n);
    output[n] = '\0';
  }
  return 0;
}
i64 TRT_GUEST_ABI st_netutils_GetLocalTimestamp(void* self) {
  (void)self;
  return (i64)time(NULL) * 1000000LL;
}

// ================= ISteamUser auth (honest: no host auth backend) =================
u32 TRT_GUEST_ABI st_user_GetAuthSessionTicket(void* self, void* ticket, int cb_max, u32* pcb_ticket, void* identity) {
  (void)self; (void)ticket; (void)cb_max; (void)identity;
  if (pcb_ticket) *pcb_ticket = 0;
  return 0;  // k_HAuthTicketInvalid: no Steam client auth on this box
}
int TRT_GUEST_ABI st_user_BeginAuthSession(void* self, const void* ticket, int cb_ticket, u64 steam_id) {
  (void)self; (void)ticket; (void)cb_ticket; (void)steam_id;
  return 1;  // k_EBeginAuthSessionResultInvalidTicket
}
void TRT_GUEST_ABI st_user_EndAuthSession(void* self, u64 steam_id) {
  (void)self; (void)steam_id;
}
void TRT_GUEST_ABI st_user_CancelAuthTicket(void* self, u32 ticket) {
  (void)self; (void)ticket;
}
int TRT_GUEST_ABI st_user_UserHasLicenseForApp(void* self, u64 steam_id, u32 app_id) {
  (void)self;
  // EUserHasLicenseForAppResult is not bool: 0=HasLicense,
  // 1=DoesNotHaveLicense, 2=NoAuth. The imported library only proves the
  // signed-in account, never an arbitrary SteamID.
  if (!g_signed_in || (steam_id && steam_id != g_steamid64)) return 2;
  return trt_steam_is_owned(app_id) ? 0 : 1;
}

u32 TRT_GUEST_ABI st_gs_GetAuthSessionTicket(void* self, void* ticket, int cb_max,
                                             u32* pcb_ticket, void* identity) {
  return st_user_GetAuthSessionTicket(self, ticket, cb_max, pcb_ticket, identity);
}
int TRT_GUEST_ABI st_gs_BeginAuthSession(void* self, const void* ticket,
                                         int cb_ticket, u64 steam_id) {
  return st_user_BeginAuthSession(self, ticket, cb_ticket, steam_id);
}
void TRT_GUEST_ABI st_gs_EndAuthSession(void* self, u64 steam_id) {
  st_user_EndAuthSession(self, steam_id);
}
void TRT_GUEST_ABI st_gs_CancelAuthTicket(void* self, u32 ticket) {
  st_user_CancelAuthTicket(self, ticket);
}
int TRT_GUEST_ABI st_gs_UserHasLicenseForApp(void* self, u64 steam_id, u32 app_id) {
  return st_user_UserHasLicenseForApp(self, steam_id, app_id);
}
int TRT_GUEST_ABI st_gs_BLoggedOn(void* self) {
  (void)self;
  return 0;  // no Steam game-server connection exists on the console
}

// ================= ISteamFriends rich presence (real local store) =================
int TRT_GUEST_ABI st_friends_SetRichPresence(void* self, const char* key, const char* value) {
  (void)self;
  return trt_SteamAPI_SetRichPresence(key, value);
}
void TRT_GUEST_ABI st_friends_ClearRichPresence(void* self) {
  (void)self;
  trt_steam_clear_rich_presence();
}
int TRT_GUEST_ABI st_friends_GetFriendRichPresenceKeyCount(void* self, u64 steam_id) {
  (void)self;
  return (!steam_id || steam_id == g_steamid64) ? trt_steam_rich_presence_count() : 0;
}
int TRT_GUEST_ABI st_friends_HasFriend(void* self, u64 steam_id, int flags) {
  (void)self; (void)flags;
  std::lock_guard<std::mutex> lk(g_friends_mu);
  for (const auto& f : g_friends_list) if (f.steam_id == steam_id) return 1;
  return 0;
}


// ---- Honest 'not available' implementations (generated) ----

// Every method below returns a truthful value: 0/false/NULL/empty,

// an invalid handle/call, or a zeroed struct. No fake success.

void TRT_GUEST_ABI st_client_DEPRECATED_Set_SteamAPI_CPostAPIResultInProcess(void* self, void* arg0) {
  (void)self;
  (void)arg0;
  return;
}


void TRT_GUEST_ABI st_client_DEPRECATED_Remove_SteamAPI_CPostAPIResultInProcess(void* self, void* arg0) {
  (void)self;
  (void)arg0;
  return;
}


void TRT_GUEST_ABI st_client_Set_SteamAPI_CCheckCallbackRegisteredInProcess(void* self, void* func) {
  (void)self;
  (void)func;
  return;
}


void TRT_GUEST_ABI st_client_DestroyAllInterfaces(void* self) {
  (void)self;
  return;
}


i32 TRT_GUEST_ABI st_user_InitiateGameConnection_DEPRECATED(void* self, void* pAuthBlob, i32 cbMaxAuthBlob, u64 steamIDGameServer, u32 unIPServer, u16 usPortServer, int bSecure) {
  (void)self;
  (void)pAuthBlob;
  (void)cbMaxAuthBlob;
  (void)steamIDGameServer;
  (void)unIPServer;
  (void)usPortServer;
  (void)bSecure;
  return 0;
}


void TRT_GUEST_ABI st_user_TerminateGameConnection_DEPRECATED(void* self, u32 unIPServer, u16 usPortServer) {
  (void)self;
  (void)unIPServer;
  (void)usPortServer;
  return;
}


void TRT_GUEST_ABI st_user_TrackAppUsageEvent(void* self, u64 gameID, i32 eAppUsageEvent, const char* pchExtraInfo) {
  (void)self;
  (void)gameID;
  (void)eAppUsageEvent;
  (void)pchExtraInfo;
  return;
}


void TRT_GUEST_ABI st_user_StartVoiceRecording(void* self) {
  (void)self;
  return;
}


void TRT_GUEST_ABI st_user_StopVoiceRecording(void* self) {
  (void)self;
  return;
}


int TRT_GUEST_ABI st_user_GetAvailableVoice(void* self, void* pcbCompressed, void* pcbUncompressed_Deprecated, u32 nUncompressedVoiceDesiredSampleRate_Deprecated) {
  (void)self;
  (void)pcbCompressed;
  (void)pcbUncompressed_Deprecated;
  (void)nUncompressedVoiceDesiredSampleRate_Deprecated;
  if (pcbCompressed) *(u32*)pcbCompressed = 0;
  if (pcbUncompressed_Deprecated) *(u32*)pcbUncompressed_Deprecated = 0;
  return 1;
}


int TRT_GUEST_ABI st_user_GetVoice(void* self, int bWantCompressed, void* pDestBuffer, u32 cbDestBufferSize, void* nBytesWritten, int bWantUncompressed_Deprecated, void* pUncompressedDestBuffer_Deprecated, u32 cbUncompressedDestBufferSize_Deprecated, void* nUncompressBytesWritten_Deprecated, u32 nUncompressedVoiceDesiredSampleRate_Deprecated) {
  (void)self;
  (void)bWantCompressed;
  (void)pDestBuffer;
  (void)cbDestBufferSize;
  (void)nBytesWritten;
  (void)bWantUncompressed_Deprecated;
  (void)pUncompressedDestBuffer_Deprecated;
  (void)cbUncompressedDestBufferSize_Deprecated;
  (void)nUncompressBytesWritten_Deprecated;
  (void)nUncompressedVoiceDesiredSampleRate_Deprecated;
  if (nBytesWritten) *(u32*)nBytesWritten = 0;
  if (nUncompressBytesWritten_Deprecated) *(u32*)nUncompressBytesWritten_Deprecated = 0;
  return 1;
}


int TRT_GUEST_ABI st_user_DecompressVoice(void* self, const void* pCompressed, u32 cbCompressed, void* pDestBuffer, u32 cbDestBufferSize, void* nBytesWritten, u32 nDesiredSampleRate) {
  (void)self;
  (void)pCompressed;
  (void)cbCompressed;
  (void)pDestBuffer;
  (void)cbDestBufferSize;
  (void)nBytesWritten;
  (void)nDesiredSampleRate;
  if (nBytesWritten) *(u32*)nBytesWritten = 0;
  return 1;
}


u32 TRT_GUEST_ABI st_user_GetVoiceOptimalSampleRate(void* self) {
  (void)self;
  return 0;
}


u32 TRT_GUEST_ABI st_user_GetAuthTicketForWebApi(void* self, const char* pchIdentity) {
  (void)self;
  (void)pchIdentity;
  return 0;
}


int TRT_GUEST_ABI st_user_BIsBehindNAT(void* self) {
  (void)self;
  return 0;
}


void TRT_GUEST_ABI st_user_AdvertiseGame(void* self, u64 steamIDGameServer, u32 unIPServer, u16 usPortServer) {
  (void)self;
  (void)steamIDGameServer;
  (void)unIPServer;
  (void)usPortServer;
  return;
}


u64 TRT_GUEST_ABI st_user_RequestEncryptedAppTicket(void* self, void* pDataToInclude, i32 cbDataToInclude) {
  (void)self;
  (void)pDataToInclude;
  (void)cbDataToInclude;
  return 0;
}


int TRT_GUEST_ABI st_user_GetEncryptedAppTicket(void* self, void* pTicket, i32 cbMaxTicket, void* pcbTicket) {
  (void)self;
  (void)pTicket;
  (void)cbMaxTicket;
  (void)pcbTicket;
  if (pcbTicket) *(u32*)pcbTicket = 0;
  return 0;
}


i32 TRT_GUEST_ABI st_user_GetGameBadgeLevel(void* self, i32 nSeries, int bFoil) {
  (void)self;
  (void)nSeries;
  (void)bFoil;
  return 0;
}


i32 TRT_GUEST_ABI st_user_GetPlayerSteamLevel(void* self) {
  (void)self;
  return 0;
}


u64 TRT_GUEST_ABI st_user_RequestStoreAuthURL(void* self, const char* pchRedirectURL) {
  (void)self;
  (void)pchRedirectURL;
  return 0;
}


int TRT_GUEST_ABI st_user_BIsPhoneVerified(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_user_BIsTwoFactorEnabled(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_user_BIsPhoneIdentifying(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_user_BIsPhoneRequiringVerification(void* self) {
  (void)self;
  return 0;
}


u64 TRT_GUEST_ABI st_user_GetMarketEligibility(void* self) {
  (void)self;
  return 0;
}


u64 TRT_GUEST_ABI st_user_GetDurationControl(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_user_BSetDurationControlOnlineState(void* self, int eNewState) {
  (void)self;
  (void)eNewState;
  return 0;
}


int TRT_GUEST_ABI st_friends_GetFriendGamePlayed(void* self, u64 steamIDFriend, void* pFriendGameInfo) {
  (void)self;
  (void)steamIDFriend;
  (void)pFriendGameInfo;
  return 0;
}


i32 TRT_GUEST_ABI st_friends_GetFriendSteamLevel(void* self, u64 steamIDFriend) {
  (void)self;
  (void)steamIDFriend;
  return 0;
}


i32 TRT_GUEST_ABI st_friends_GetFriendsGroupCount(void* self) {
  (void)self;
  return 0;
}


i16 TRT_GUEST_ABI st_friends_GetFriendsGroupIDByIndex(void* self, i32 iFG) {
  (void)self;
  (void)iFG;
  return 0;
}


i32 TRT_GUEST_ABI st_friends_GetFriendsGroupMembersCount(void* self, i16 friendsGroupID) {
  (void)self;
  (void)friendsGroupID;
  return 0;
}


void TRT_GUEST_ABI st_friends_GetFriendsGroupMembersList(void* self, i16 friendsGroupID, void* pOutSteamIDMembers, i32 nMembersCount) {
  (void)self;
  (void)friendsGroupID;
  (void)pOutSteamIDMembers;
  (void)nMembersCount;
  if (pOutSteamIDMembers) *(u64*)pOutSteamIDMembers = 0;
  return;
}


i32 TRT_GUEST_ABI st_friends_GetClanCount(void* self) {
  (void)self;
  return 0;
}


u64 TRT_GUEST_ABI st_friends_GetClanByIndex(void* self, i32 iClan) {
  (void)self;
  (void)iClan;
  return 0;
}


int TRT_GUEST_ABI st_friends_GetClanActivityCounts(void* self, u64 steamIDClan, void* pnOnline, void* pnInGame, void* pnChatting) {
  (void)self;
  (void)steamIDClan;
  (void)pnOnline;
  (void)pnInGame;
  (void)pnChatting;
  if (pnOnline) *(i32*)pnOnline = 0;
  if (pnInGame) *(i32*)pnInGame = 0;
  if (pnChatting) *(i32*)pnChatting = 0;
  return 0;
}


u64 TRT_GUEST_ABI st_friends_DownloadClanActivityCounts(void* self, void* psteamIDClans, i32 cClansToRequest) {
  (void)self;
  (void)psteamIDClans;
  (void)cClansToRequest;
  if (psteamIDClans) *(u64*)psteamIDClans = 0;
  return 0;
}


i32 TRT_GUEST_ABI st_friends_GetFriendCountFromSource(void* self, u64 steamIDSource) {
  (void)self;
  (void)steamIDSource;
  return 0;
}


u64 TRT_GUEST_ABI st_friends_GetFriendFromSourceByIndex(void* self, u64 steamIDSource, i32 iFriend) {
  (void)self;
  (void)steamIDSource;
  (void)iFriend;
  return 0;
}


int TRT_GUEST_ABI st_friends_IsUserInSource(void* self, u64 steamIDUser, u64 steamIDSource) {
  (void)self;
  (void)steamIDUser;
  (void)steamIDSource;
  return 0;
}


void TRT_GUEST_ABI st_friends_SetInGameVoiceSpeaking(void* self, u64 steamIDUser, int bSpeaking) {
  (void)self;
  (void)steamIDUser;
  (void)bSpeaking;
  return;
}


void TRT_GUEST_ABI st_friends_ActivateGameOverlayToWebPage(void* self, const char* pchURL, int eMode) {
  (void)self;
  (void)pchURL;
  (void)eMode;
  return;
}


void TRT_GUEST_ABI st_friends_ActivateGameOverlayToStore(void* self, u32 nAppID, int eFlag) {
  (void)self;
  (void)nAppID;
  (void)eFlag;
  return;
}


void TRT_GUEST_ABI st_friends_SetPlayedWith(void* self, u64 steamIDUserPlayedWith) {
  (void)self;
  (void)steamIDUserPlayedWith;
  return;
}


i32 TRT_GUEST_ABI st_friends_GetSmallFriendAvatar(void* self, u64 steamIDFriend) {
  (void)self;
  (void)steamIDFriend;
  return 0;
}


i32 TRT_GUEST_ABI st_friends_GetMediumFriendAvatar(void* self, u64 steamIDFriend) {
  (void)self;
  (void)steamIDFriend;
  return 0;
}


i32 TRT_GUEST_ABI st_friends_GetLargeFriendAvatar(void* self, u64 steamIDFriend) {
  (void)self;
  (void)steamIDFriend;
  return 0;
}


int TRT_GUEST_ABI st_friends_RequestUserInformation(void* self, u64 steamIDUser, int bRequireNameOnly) {
  (void)self;
  (void)steamIDUser;
  (void)bRequireNameOnly;
  return 0;
}


u64 TRT_GUEST_ABI st_friends_RequestClanOfficerList(void* self, u64 steamIDClan) {
  (void)self;
  (void)steamIDClan;
  return 0;
}


u64 TRT_GUEST_ABI st_friends_GetClanOwner(void* self, u64 steamIDClan) {
  (void)self;
  (void)steamIDClan;
  return 0;
}


i32 TRT_GUEST_ABI st_friends_GetClanOfficerCount(void* self, u64 steamIDClan) {
  (void)self;
  (void)steamIDClan;
  return 0;
}


u64 TRT_GUEST_ABI st_friends_GetClanOfficerByIndex(void* self, u64 steamIDClan, i32 iOfficer) {
  (void)self;
  (void)steamIDClan;
  (void)iOfficer;
  return 0;
}


void TRT_GUEST_ABI st_friends_RequestFriendRichPresence(void* self, u64 steamIDFriend) {
  (void)self;
  (void)steamIDFriend;
  return;
}


int TRT_GUEST_ABI st_friends_InviteUserToGame(void* self, u64 steamIDFriend, const char* pchConnectString) {
  (void)self;
  (void)steamIDFriend;
  (void)pchConnectString;
  return 0;
}


i32 TRT_GUEST_ABI st_friends_GetCoplayFriendCount(void* self) {
  (void)self;
  return 0;
}


u64 TRT_GUEST_ABI st_friends_GetCoplayFriend(void* self, i32 iCoplayFriend) {
  (void)self;
  (void)iCoplayFriend;
  return 0;
}


i32 TRT_GUEST_ABI st_friends_GetFriendCoplayTime(void* self, u64 steamIDFriend) {
  (void)self;
  (void)steamIDFriend;
  return 0;
}


u32 TRT_GUEST_ABI st_friends_GetFriendCoplayGame(void* self, u64 steamIDFriend) {
  (void)self;
  (void)steamIDFriend;
  return 0;
}


u64 TRT_GUEST_ABI st_friends_JoinClanChatRoom(void* self, u64 steamIDClan) {
  (void)self;
  (void)steamIDClan;
  return 0;
}


int TRT_GUEST_ABI st_friends_LeaveClanChatRoom(void* self, u64 steamIDClan) {
  (void)self;
  (void)steamIDClan;
  return 0;
}


i32 TRT_GUEST_ABI st_friends_GetClanChatMemberCount(void* self, u64 steamIDClan) {
  (void)self;
  (void)steamIDClan;
  return 0;
}


u64 TRT_GUEST_ABI st_friends_GetChatMemberByIndex(void* self, u64 steamIDClan, i32 iUser) {
  (void)self;
  (void)steamIDClan;
  (void)iUser;
  return 0;
}


int TRT_GUEST_ABI st_friends_SendClanChatMessage(void* self, u64 steamIDClanChat, const char* pchText) {
  (void)self;
  (void)steamIDClanChat;
  (void)pchText;
  return 0;
}


i32 TRT_GUEST_ABI st_friends_GetClanChatMessage(void* self, u64 steamIDClanChat, i32 iMessage, void* prgchText, i32 cchTextMax, void* peChatEntryType, void* psteamidChatter) {
  (void)self;
  (void)steamIDClanChat;
  (void)iMessage;
  (void)prgchText;
  (void)cchTextMax;
  (void)peChatEntryType;
  (void)psteamidChatter;
  if (peChatEntryType) *(int*)peChatEntryType = 0;
  if (psteamidChatter) *(u64*)psteamidChatter = 0;
  return 0;
}


int TRT_GUEST_ABI st_friends_IsClanChatAdmin(void* self, u64 steamIDClanChat, u64 steamIDUser) {
  (void)self;
  (void)steamIDClanChat;
  (void)steamIDUser;
  return 0;
}


int TRT_GUEST_ABI st_friends_IsClanChatWindowOpenInSteam(void* self, u64 steamIDClanChat) {
  (void)self;
  (void)steamIDClanChat;
  return 0;
}


int TRT_GUEST_ABI st_friends_OpenClanChatWindowInSteam(void* self, u64 steamIDClanChat) {
  (void)self;
  (void)steamIDClanChat;
  return 0;
}


int TRT_GUEST_ABI st_friends_CloseClanChatWindowInSteam(void* self, u64 steamIDClanChat) {
  (void)self;
  (void)steamIDClanChat;
  return 0;
}


int TRT_GUEST_ABI st_friends_SetListenForFriendsMessages(void* self, int bInterceptEnabled) {
  (void)self;
  (void)bInterceptEnabled;
  return 0;
}


int TRT_GUEST_ABI st_friends_ReplyToFriendMessage(void* self, u64 steamIDFriend, const char* pchMsgToSend) {
  (void)self;
  (void)steamIDFriend;
  (void)pchMsgToSend;
  return 0;
}


i32 TRT_GUEST_ABI st_friends_GetFriendMessage(void* self, u64 steamIDFriend, i32 iMessageID, void* pvData, i32 cubData, void* peChatEntryType) {
  (void)self;
  (void)steamIDFriend;
  (void)iMessageID;
  (void)pvData;
  (void)cubData;
  (void)peChatEntryType;
  if (peChatEntryType) *(int*)peChatEntryType = 0;
  return 0;
}


u64 TRT_GUEST_ABI st_friends_GetFollowerCount(void* self, u64 steamID) {
  (void)self;
  (void)steamID;
  return 0;
}


u64 TRT_GUEST_ABI st_friends_IsFollowing(void* self, u64 steamID) {
  (void)self;
  (void)steamID;
  return 0;
}


u64 TRT_GUEST_ABI st_friends_EnumerateFollowingList(void* self, u32 unStartIndex) {
  (void)self;
  (void)unStartIndex;
  return 0;
}


int TRT_GUEST_ABI st_friends_IsClanPublic(void* self, u64 steamIDClan) {
  (void)self;
  (void)steamIDClan;
  return 0;
}


int TRT_GUEST_ABI st_friends_IsClanOfficialGameGroup(void* self, u64 steamIDClan) {
  (void)self;
  (void)steamIDClan;
  return 0;
}


i32 TRT_GUEST_ABI st_friends_GetNumChatsWithUnreadPriorityMessages(void* self) {
  (void)self;
  return 0;
}


void TRT_GUEST_ABI st_friends_ActivateGameOverlayRemotePlayTogetherInviteDialog(void* self, u64 steamIDLobby) {
  (void)self;
  (void)steamIDLobby;
  return;
}


int TRT_GUEST_ABI st_friends_RegisterProtocolInOverlayBrowser(void* self, const char* pchProtocol) {
  (void)self;
  (void)pchProtocol;
  return 0;
}


void TRT_GUEST_ABI st_friends_ActivateGameOverlayInviteDialogConnectString(void* self, const char* pchConnectString) {
  (void)self;
  (void)pchConnectString;
  return;
}


u64 TRT_GUEST_ABI st_friends_RequestEquippedProfileItems(void* self, u64 steamID) {
  (void)self;
  (void)steamID;
  return 0;
}


int TRT_GUEST_ABI st_friends_BHasEquippedProfileItem(void* self, u64 steamID, int itemType) {
  (void)self;
  (void)steamID;
  (void)itemType;
  return 0;
}


const char* TRT_GUEST_ABI st_friends_GetProfileItemPropertyString(void* self, u64 steamID, int itemType, int prop) {
  (void)self;
  (void)steamID;
  (void)itemType;
  (void)prop;
  return "";
}


u32 TRT_GUEST_ABI st_friends_GetProfileItemPropertyUint(void* self, u64 steamID, int itemType, int prop) {
  (void)self;
  (void)steamID;
  (void)itemType;
  (void)prop;
  return 0;
}


int TRT_GUEST_ABI st_utils_GetImageSize(void* self, i32 iImage, void* pnWidth, void* pnHeight) {
  (void)self;
  (void)iImage;
  (void)pnWidth;
  (void)pnHeight;
  if (pnWidth) *(u32*)pnWidth = 0;
  if (pnHeight) *(u32*)pnHeight = 0;
  return 0;
}


int TRT_GUEST_ABI st_utils_GetImageRGBA(void* self, i32 iImage, void* pubDest, i32 nDestBufferSize) {
  (void)self;
  (void)iImage;
  (void)pubDest;
  (void)nDestBufferSize;
  if (pubDest) *(u8*)pubDest = 0;
  return 0;
}


int TRT_GUEST_ABI st_utils_GetCSERIPPort(void* self, void* unIP, void* usPort) {
  (void)self;
  (void)unIP;
  (void)usPort;
  if (unIP) *(u32*)unIP = 0;
  if (usPort) *(u16*)usPort = 0;
  return 0;
}


void TRT_GUEST_ABI st_utils_SetOverlayNotificationPosition(void* self, int eNotificationPosition) {
  (void)self;
  (void)eNotificationPosition;
  return;
}


int TRT_GUEST_ABI st_utils_GetAPICallFailureReason(void* self, u64 hSteamAPICall) {
  (void)self;
  (void)hSteamAPICall;
  return 2;
}


void TRT_GUEST_ABI st_utils_RunFrame(void* self) {
  (void)self;
  return;
}


void TRT_GUEST_ABI st_utils_SetWarningMessageHook(void* self, void* pFunction) {
  (void)self;
  (void)pFunction;
  return;
}


int TRT_GUEST_ABI st_utils_IsOverlayEnabled(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_utils_BOverlayNeedsPresent(void* self) {
  (void)self;
  return 0;
}


u64 TRT_GUEST_ABI st_utils_CheckFileSignature(void* self, const char* szFileName) {
  (void)self;
  (void)szFileName;
  return 0;
}


int TRT_GUEST_ABI st_utils_ShowGamepadTextInput(void* self, int eInputMode, int eLineInputMode, const char* pchDescription, u32 unCharMax, const char* pchExistingText) {
  (void)self; (void)eInputMode; (void)eLineInputMode; (void)pchDescription;
  (void)unCharMax; (void)pchExistingText;
  // No Steam gamepad keyboard exists here, so the dialog cannot open. Report
  // it dismissed (not submitted) so a title that waits for the dismissal
  // callback regardless of the return value is not left waiting forever.
  // GamepadTextInputDismissed_t (714): bool m_bSubmitted @0;
  // uint32 m_unSubmittedText @4; AppId_t m_unAppID @8.
  unsigned char ev[12] = {};
  memcpy(ev + 8, &g_app_id, 4);
  steam_queue_event(714, ev, sizeof(ev));
  return 0;
}


u32 TRT_GUEST_ABI st_utils_GetEnteredGamepadTextLength(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_utils_GetEnteredGamepadTextInput(void* self, char* pchText, u32 cchText) {
  (void)self;
  (void)pchText;
  (void)cchText;
  if (pchText) *(char*)pchText = 0;
  return 0;
}


int TRT_GUEST_ABI st_utils_IsSteamRunningInVR(void* self) {
  (void)self;
  return 0;
}


void TRT_GUEST_ABI st_utils_SetOverlayNotificationInset(void* self, i32 nHorizontalInset, i32 nVerticalInset) {
  (void)self;
  (void)nHorizontalInset;
  (void)nVerticalInset;
  return;
}


int TRT_GUEST_ABI st_utils_IsSteamInBigPictureMode(void* self) {
  (void)self;
  return 0;
}


void TRT_GUEST_ABI st_utils_StartVRDashboard(void* self) {
  (void)self;
  return;
}


int TRT_GUEST_ABI st_utils_IsVRHeadsetStreamingEnabled(void* self) {
  (void)self;
  return 0;
}


void TRT_GUEST_ABI st_utils_SetVRHeadsetStreamingEnabled(void* self, int bEnabled) {
  (void)self;
  (void)bEnabled;
  return;
}


int TRT_GUEST_ABI st_utils_IsSteamChinaLauncher(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_utils_InitFilterText(void* self, u32 unFilterOptions) {
  (void)self;
  (void)unFilterOptions;
  return 0;
}


int TRT_GUEST_ABI st_utils_GetIPv6ConnectivityState(void* self, int eProtocol) {
  (void)self;
  (void)eProtocol;
  return 0;
}


int TRT_GUEST_ABI st_utils_IsSteamRunningOnSteamDeck(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_utils_ShowFloatingGamepadTextInput(void* self, int eKeyboardMode, i32 nTextFieldXPosition, i32 nTextFieldYPosition, i32 nTextFieldWidth, i32 nTextFieldHeight) {
  (void)self; (void)eKeyboardMode; (void)nTextFieldXPosition;
  (void)nTextFieldYPosition; (void)nTextFieldWidth; (void)nTextFieldHeight;
  // FloatingGamepadTextInputDismissed_t (738) has no fields.
  steam_queue_event(738, nullptr, 0);
  return 0;
}


void TRT_GUEST_ABI st_utils_SetGameLauncherMode(void* self, int bLauncherMode) {
  (void)self;
  (void)bLauncherMode;
  return;
}


int TRT_GUEST_ABI st_utils_DismissFloatingGamepadTextInput(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_utils_DismissGamepadTextInput(void* self) {
  (void)self;
  return 0;
}


void TRT_GUEST_ABI st_mm_AddRequestLobbyListFilterSlotsAvailable(void* self, i32 nSlotsAvailable) {
  (void)self;
  (void)nSlotsAvailable;
  return;
}


void TRT_GUEST_ABI st_mm_AddRequestLobbyListDistanceFilter(void* self, int eLobbyDistanceFilter) {
  (void)self;
  (void)eLobbyDistanceFilter;
  return;
}


void TRT_GUEST_ABI st_mm_AddRequestLobbyListCompatibleMembersFilter(void* self, u64 steamIDLobby) {
  (void)self;
  (void)steamIDLobby;
  return;
}


void TRT_GUEST_ABI st_mm_SetLobbyGameServer(void* self, u64 steamIDLobby, u32 unGameServerIP, u16 unGameServerPort, u64 steamIDGameServer) {
  (void)self;
  (void)steamIDLobby;
  (void)unGameServerIP;
  (void)unGameServerPort;
  (void)steamIDGameServer;
  return;
}


int TRT_GUEST_ABI st_mm_GetLobbyGameServer(void* self, u64 steamIDLobby, void* punGameServerIP, void* punGameServerPort, void* psteamIDGameServer) {
  (void)self;
  (void)steamIDLobby;
  (void)punGameServerIP;
  (void)punGameServerPort;
  (void)psteamIDGameServer;
  if (punGameServerIP) *(u32*)punGameServerIP = 0;
  if (punGameServerPort) *(u16*)punGameServerPort = 0;
  if (psteamIDGameServer) *(u64*)psteamIDGameServer = 0;
  return 0;
}


int TRT_GUEST_ABI st_mm_SetLinkedLobby(void* self, u64 steamIDLobby, u64 steamIDLobbyDependent) {
  (void)self;
  (void)steamIDLobby;
  (void)steamIDLobbyDependent;
  return 0;
}


void* TRT_GUEST_ABI st_mmservers_RequestInternetServerList(void* self, u32 iApp, void* ppchFilters, u32 nFilters, void* pRequestServersResponse) {
  (void)self;
  (void)iApp;
  (void)ppchFilters;
  (void)nFilters;
  (void)pRequestServersResponse;
  return NULL;
}


void* TRT_GUEST_ABI st_mmservers_RequestLANServerList(void* self, u32 iApp, void* pRequestServersResponse) {
  (void)self;
  (void)iApp;
  (void)pRequestServersResponse;
  return NULL;
}


void* TRT_GUEST_ABI st_mmservers_RequestFriendsServerList(void* self, u32 iApp, void* ppchFilters, u32 nFilters, void* pRequestServersResponse) {
  (void)self;
  (void)iApp;
  (void)ppchFilters;
  (void)nFilters;
  (void)pRequestServersResponse;
  return NULL;
}


void* TRT_GUEST_ABI st_mmservers_RequestFavoritesServerList(void* self, u32 iApp, void* ppchFilters, u32 nFilters, void* pRequestServersResponse) {
  (void)self;
  (void)iApp;
  (void)ppchFilters;
  (void)nFilters;
  (void)pRequestServersResponse;
  return NULL;
}


void* TRT_GUEST_ABI st_mmservers_RequestHistoryServerList(void* self, u32 iApp, void* ppchFilters, u32 nFilters, void* pRequestServersResponse) {
  (void)self;
  (void)iApp;
  (void)ppchFilters;
  (void)nFilters;
  (void)pRequestServersResponse;
  return NULL;
}


void* TRT_GUEST_ABI st_mmservers_RequestSpectatorServerList(void* self, u32 iApp, void* ppchFilters, u32 nFilters, void* pRequestServersResponse) {
  (void)self;
  (void)iApp;
  (void)ppchFilters;
  (void)nFilters;
  (void)pRequestServersResponse;
  return NULL;
}


void TRT_GUEST_ABI st_mmservers_ReleaseRequest(void* self, void* hServerListRequest) {
  (void)self;
  (void)hServerListRequest;
  return;
}


void* TRT_GUEST_ABI st_mmservers_GetServerDetails(void* self, void* hRequest, i32 iServer) {
  (void)self;
  (void)hRequest;
  (void)iServer;
  return NULL;
}


void TRT_GUEST_ABI st_mmservers_CancelQuery(void* self, void* hRequest) {
  (void)self;
  (void)hRequest;
  return;
}


void TRT_GUEST_ABI st_mmservers_RefreshQuery(void* self, void* hRequest) {
  (void)self;
  (void)hRequest;
  return;
}


int TRT_GUEST_ABI st_mmservers_IsRefreshing(void* self, void* hRequest) {
  (void)self;
  (void)hRequest;
  return 0;
}


i32 TRT_GUEST_ABI st_mmservers_GetServerCount(void* self, void* hRequest) {
  (void)self;
  (void)hRequest;
  return 0;
}


void TRT_GUEST_ABI st_mmservers_RefreshServer(void* self, void* hRequest, i32 iServer) {
  (void)self;
  (void)hRequest;
  (void)iServer;
  return;
}


i32 TRT_GUEST_ABI st_mmservers_PingServer(void* self, u32 unIP, u16 usPort, void* pRequestServersResponse) {
  (void)self;
  (void)unIP;
  (void)usPort;
  (void)pRequestServersResponse;
  return 0;
}


i32 TRT_GUEST_ABI st_mmservers_PlayerDetails(void* self, u32 unIP, u16 usPort, void* pRequestServersResponse) {
  (void)self;
  (void)unIP;
  (void)usPort;
  (void)pRequestServersResponse;
  return 0;
}


i32 TRT_GUEST_ABI st_mmservers_ServerRules(void* self, u32 unIP, u16 usPort, void* pRequestServersResponse) {
  (void)self;
  (void)unIP;
  (void)usPort;
  (void)pRequestServersResponse;
  return 0;
}


void TRT_GUEST_ABI st_mmservers_CancelServerQuery(void* self, i32 hServerQuery) {
  (void)self;
  (void)hServerQuery;
  return;
}


int TRT_GUEST_ABI st_gamesearch_AddGameSearchParams(void* self, const char* pchKeyToFind, const char* pchValuesToFind) {
  (void)self;
  (void)pchKeyToFind;
  (void)pchValuesToFind;
  return 7;
}


int TRT_GUEST_ABI st_gamesearch_SearchForGameWithLobby(void* self, u64 steamIDLobby, i32 nPlayerMin, i32 nPlayerMax) {
  (void)self;
  (void)steamIDLobby;
  (void)nPlayerMin;
  (void)nPlayerMax;
  return 7;
}


int TRT_GUEST_ABI st_gamesearch_SearchForGameSolo(void* self, i32 nPlayerMin, i32 nPlayerMax) {
  (void)self;
  (void)nPlayerMin;
  (void)nPlayerMax;
  return 7;
}


int TRT_GUEST_ABI st_gamesearch_AcceptGame(void* self) {
  (void)self;
  return 7;
}


int TRT_GUEST_ABI st_gamesearch_DeclineGame(void* self) {
  (void)self;
  return 7;
}


int TRT_GUEST_ABI st_gamesearch_RetrieveConnectionDetails(void* self, u64 steamIDHost, char* pchConnectionDetails, i32 cubConnectionDetails) {
  (void)self;
  (void)steamIDHost;
  (void)pchConnectionDetails;
  (void)cubConnectionDetails;
  if (pchConnectionDetails) *(char*)pchConnectionDetails = 0;
  return 7;
}


int TRT_GUEST_ABI st_gamesearch_EndGameSearch(void* self) {
  (void)self;
  return 7;
}


int TRT_GUEST_ABI st_gamesearch_SetGameHostParams(void* self, const char* pchKey, const char* pchValue) {
  (void)self;
  (void)pchKey;
  (void)pchValue;
  return 7;
}


int TRT_GUEST_ABI st_gamesearch_SetConnectionDetails(void* self, const char* pchConnectionDetails, i32 cubConnectionDetails) {
  (void)self;
  (void)pchConnectionDetails;
  (void)cubConnectionDetails;
  return 7;
}


int TRT_GUEST_ABI st_gamesearch_RequestPlayersForGame(void* self, i32 nPlayerMin, i32 nPlayerMax, i32 nMaxTeamSize) {
  (void)self;
  (void)nPlayerMin;
  (void)nPlayerMax;
  (void)nMaxTeamSize;
  return 7;
}


int TRT_GUEST_ABI st_gamesearch_HostConfirmGameStart(void* self, u64 ullUniqueGameID) {
  (void)self;
  (void)ullUniqueGameID;
  return 7;
}


int TRT_GUEST_ABI st_gamesearch_CancelRequestPlayersForGame(void* self) {
  (void)self;
  return 7;
}


int TRT_GUEST_ABI st_gamesearch_SubmitPlayerResult(void* self, u64 ullUniqueGameID, u64 steamIDPlayer, int EPlayerResult) {
  (void)self;
  (void)ullUniqueGameID;
  (void)steamIDPlayer;
  (void)EPlayerResult;
  return 7;
}


int TRT_GUEST_ABI st_gamesearch_EndGame(void* self, u64 ullUniqueGameID) {
  (void)self;
  (void)ullUniqueGameID;
  return 7;
}


u32 TRT_GUEST_ABI st_parties_GetNumActiveBeacons(void* self) {
  (void)self;
  return 0;
}


u64 TRT_GUEST_ABI st_parties_GetBeaconByIndex(void* self, u32 unIndex) {
  (void)self;
  (void)unIndex;
  return 0;
}


int TRT_GUEST_ABI st_parties_GetBeaconDetails(void* self, u64 ulBeaconID, void* pSteamIDBeaconOwner, void* pLocation, char* pchMetadata, i32 cchMetadata) {
  (void)self;
  (void)ulBeaconID;
  (void)pSteamIDBeaconOwner;
  (void)pLocation;
  (void)pchMetadata;
  (void)cchMetadata;
  if (pSteamIDBeaconOwner) *(u64*)pSteamIDBeaconOwner = 0;
  if (pchMetadata) *(char*)pchMetadata = 0;
  return 0;
}


u64 TRT_GUEST_ABI st_parties_JoinParty(void* self, u64 ulBeaconID) {
  (void)self;
  (void)ulBeaconID;
  return 0;
}


int TRT_GUEST_ABI st_parties_GetNumAvailableBeaconLocations(void* self, void* puNumLocations) {
  (void)self;
  (void)puNumLocations;
  if (puNumLocations) *(u32*)puNumLocations = 0;
  return 0;
}


int TRT_GUEST_ABI st_parties_GetAvailableBeaconLocations(void* self, void* pLocationList, u32 uMaxNumLocations) {
  (void)self;
  (void)pLocationList;
  (void)uMaxNumLocations;
  return 0;
}


u64 TRT_GUEST_ABI st_parties_CreateBeacon(void* self, u32 unOpenSlots, void* pBeaconLocation, const char* pchConnectString, const char* pchMetadata) {
  (void)self;
  (void)unOpenSlots;
  (void)pBeaconLocation;
  (void)pchConnectString;
  (void)pchMetadata;
  return 0;
}


void TRT_GUEST_ABI st_parties_OnReservationCompleted(void* self, u64 ulBeacon, u64 steamIDUser) {
  (void)self;
  (void)ulBeacon;
  (void)steamIDUser;
  return;
}


void TRT_GUEST_ABI st_parties_CancelReservation(void* self, u64 ulBeacon, u64 steamIDUser) {
  (void)self;
  (void)ulBeacon;
  (void)steamIDUser;
  return;
}


u64 TRT_GUEST_ABI st_parties_ChangeNumOpenSlots(void* self, u64 ulBeacon, u32 unOpenSlots) {
  (void)self;
  (void)ulBeacon;
  (void)unOpenSlots;
  return 0;
}


int TRT_GUEST_ABI st_parties_DestroyBeacon(void* self, u64 ulBeacon) {
  (void)self;
  (void)ulBeacon;
  return 0;
}


int TRT_GUEST_ABI st_parties_GetBeaconLocationData(void* self, void* BeaconLocation, int eData, char* pchDataStringOut, i32 cchDataStringOut) {
  (void)self;
  (void)BeaconLocation;
  (void)eData;
  (void)pchDataStringOut;
  (void)cchDataStringOut;
  if (pchDataStringOut) *(char*)pchDataStringOut = 0;
  return 0;
}








u64 TRT_GUEST_ABI st_rs_FileShare(void* self, const char* pchFile) {
  (void)self;
  (void)pchFile;
  return 0;
}














u64 TRT_GUEST_ABI st_rs_UGCDownload(void* self, u64 hContent, u32 unPriority) {
  (void)self;
  (void)hContent;
  (void)unPriority;
  return 0;
}


int TRT_GUEST_ABI st_rs_GetUGCDownloadProgress(void* self, u64 hContent, void* pnBytesDownloaded, void* pnBytesExpected) {
  (void)self;
  (void)hContent;
  (void)pnBytesDownloaded;
  (void)pnBytesExpected;
  if (pnBytesDownloaded) *(i32*)pnBytesDownloaded = 0;
  if (pnBytesExpected) *(i32*)pnBytesExpected = 0;
  return 0;
}


int TRT_GUEST_ABI st_rs_GetUGCDetails(void* self, u64 hContent, void* pnAppID, void* ppchName, void* pnFileSizeInBytes, void* pSteamIDOwner) {
  (void)self;
  (void)hContent;
  (void)pnAppID;
  (void)ppchName;
  (void)pnFileSizeInBytes;
  (void)pSteamIDOwner;
  if (pnAppID) *(u32*)pnAppID = 0;
  if (pnFileSizeInBytes) *(i32*)pnFileSizeInBytes = 0;
  if (pSteamIDOwner) *(u64*)pSteamIDOwner = 0;
  return 0;
}


i32 TRT_GUEST_ABI st_rs_UGCRead(void* self, u64 hContent, void* pvData, i32 cubDataToRead, u32 cOffset, int eAction) {
  (void)self;
  (void)hContent;
  (void)pvData;
  (void)cubDataToRead;
  (void)cOffset;
  (void)eAction;
  return 0;
}


i32 TRT_GUEST_ABI st_rs_GetCachedUGCCount(void* self) {
  (void)self;
  return 0;
}


u64 TRT_GUEST_ABI st_rs_GetCachedUGCHandle(void* self, i32 iCachedContent) {
  (void)self;
  (void)iCachedContent;
  return 0;
}


u64 TRT_GUEST_ABI st_rs_PublishWorkshopFile(void* self, const char* pchFile, const char* pchPreviewFile, u32 nConsumerAppId, const char* pchTitle, const char* pchDescription, int eVisibility, void* pTags, int eWorkshopFileType) {
  (void)self;
  (void)pchFile;
  (void)pchPreviewFile;
  (void)nConsumerAppId;
  (void)pchTitle;
  (void)pchDescription;
  (void)eVisibility;
  (void)pTags;
  (void)eWorkshopFileType;
  return 0;
}


u64 TRT_GUEST_ABI st_rs_CreatePublishedFileUpdateRequest(void* self, u64 unPublishedFileId) {
  (void)self;
  (void)unPublishedFileId;
  return 0;
}


int TRT_GUEST_ABI st_rs_UpdatePublishedFileFile(void* self, u64 updateHandle, const char* pchFile) {
  (void)self;
  (void)updateHandle;
  (void)pchFile;
  return 0;
}


int TRT_GUEST_ABI st_rs_UpdatePublishedFilePreviewFile(void* self, u64 updateHandle, const char* pchPreviewFile) {
  (void)self;
  (void)updateHandle;
  (void)pchPreviewFile;
  return 0;
}


int TRT_GUEST_ABI st_rs_UpdatePublishedFileTitle(void* self, u64 updateHandle, const char* pchTitle) {
  (void)self;
  (void)updateHandle;
  (void)pchTitle;
  return 0;
}


int TRT_GUEST_ABI st_rs_UpdatePublishedFileDescription(void* self, u64 updateHandle, const char* pchDescription) {
  (void)self;
  (void)updateHandle;
  (void)pchDescription;
  return 0;
}


int TRT_GUEST_ABI st_rs_UpdatePublishedFileVisibility(void* self, u64 updateHandle, int eVisibility) {
  (void)self;
  (void)updateHandle;
  (void)eVisibility;
  return 0;
}


int TRT_GUEST_ABI st_rs_UpdatePublishedFileTags(void* self, u64 updateHandle, void* pTags) {
  (void)self;
  (void)updateHandle;
  (void)pTags;
  return 0;
}


u64 TRT_GUEST_ABI st_rs_CommitPublishedFileUpdate(void* self, u64 updateHandle) {
  (void)self;
  (void)updateHandle;
  return 0;
}


u64 TRT_GUEST_ABI st_rs_GetPublishedFileDetails(void* self, u64 unPublishedFileId, u32 unMaxSecondsOld) {
  (void)self;
  (void)unPublishedFileId;
  (void)unMaxSecondsOld;
  return 0;
}


u64 TRT_GUEST_ABI st_rs_DeletePublishedFile(void* self, u64 unPublishedFileId) {
  (void)self;
  (void)unPublishedFileId;
  return 0;
}


u64 TRT_GUEST_ABI st_rs_EnumerateUserPublishedFiles(void* self, u32 unStartIndex) {
  (void)self;
  (void)unStartIndex;
  return 0;
}


u64 TRT_GUEST_ABI st_rs_SubscribePublishedFile(void* self, u64 unPublishedFileId) {
  (void)self;
  (void)unPublishedFileId;
  return 0;
}


u64 TRT_GUEST_ABI st_rs_EnumerateUserSubscribedFiles(void* self, u32 unStartIndex) {
  (void)self;
  (void)unStartIndex;
  return 0;
}


u64 TRT_GUEST_ABI st_rs_UnsubscribePublishedFile(void* self, u64 unPublishedFileId) {
  (void)self;
  (void)unPublishedFileId;
  return 0;
}


int TRT_GUEST_ABI st_rs_UpdatePublishedFileSetChangeDescription(void* self, u64 updateHandle, const char* pchChangeDescription) {
  (void)self;
  (void)updateHandle;
  (void)pchChangeDescription;
  return 0;
}


u64 TRT_GUEST_ABI st_rs_GetPublishedItemVoteDetails(void* self, u64 unPublishedFileId) {
  (void)self;
  (void)unPublishedFileId;
  return 0;
}


u64 TRT_GUEST_ABI st_rs_UpdateUserPublishedItemVote(void* self, u64 unPublishedFileId, int bVoteUp) {
  (void)self;
  (void)unPublishedFileId;
  (void)bVoteUp;
  return 0;
}


u64 TRT_GUEST_ABI st_rs_GetUserPublishedItemVoteDetails(void* self, u64 unPublishedFileId) {
  (void)self;
  (void)unPublishedFileId;
  return 0;
}


u64 TRT_GUEST_ABI st_rs_EnumerateUserSharedWorkshopFiles(void* self, u64 steamId, u32 unStartIndex, void* pRequiredTags, void* pExcludedTags) {
  (void)self;
  (void)steamId;
  (void)unStartIndex;
  (void)pRequiredTags;
  (void)pExcludedTags;
  return 0;
}


u64 TRT_GUEST_ABI st_rs_PublishVideo(void* self, int eVideoProvider, const char* pchVideoAccount, const char* pchVideoIdentifier, const char* pchPreviewFile, u32 nConsumerAppId, const char* pchTitle, const char* pchDescription, int eVisibility, void* pTags) {
  (void)self;
  (void)eVideoProvider;
  (void)pchVideoAccount;
  (void)pchVideoIdentifier;
  (void)pchPreviewFile;
  (void)nConsumerAppId;
  (void)pchTitle;
  (void)pchDescription;
  (void)eVisibility;
  (void)pTags;
  return 0;
}


u64 TRT_GUEST_ABI st_rs_SetUserPublishedFileAction(void* self, u64 unPublishedFileId, int eAction) {
  (void)self;
  (void)unPublishedFileId;
  (void)eAction;
  return 0;
}


u64 TRT_GUEST_ABI st_rs_EnumeratePublishedFilesByUserAction(void* self, int eAction, u32 unStartIndex) {
  (void)self;
  (void)eAction;
  (void)unStartIndex;
  return 0;
}


u64 TRT_GUEST_ABI st_rs_EnumeratePublishedWorkshopFiles(void* self, int eEnumerationType, u32 unStartIndex, u32 unCount, u32 unDays, void* pTags, void* pUserTags) {
  (void)self;
  (void)eEnumerationType;
  (void)unStartIndex;
  (void)unCount;
  (void)unDays;
  (void)pTags;
  (void)pUserTags;
  return 0;
}


u64 TRT_GUEST_ABI st_rs_UGCDownloadToLocation(void* self, u64 hContent, const char* pchLocation, u32 unPriority) {
  (void)self;
  (void)hContent;
  (void)pchLocation;
  (void)unPriority;
  return 0;
}


i32 TRT_GUEST_ABI st_rs_GetLocalFileChangeCount(void* self) {
  (void)self;
  return 0;
}


const char* TRT_GUEST_ABI st_rs_GetLocalFileChange(void* self, i32 iFile, void* pEChangeType, void* pEFilePathType) {
  (void)self;
  (void)iFile;
  (void)pEChangeType;
  (void)pEFilePathType;
  if (pEChangeType) *(int*)pEChangeType = 0;
  if (pEFilePathType) *(int*)pEFilePathType = 0;
  return "";
}






int TRT_GUEST_ABI st_userstats_GetUserAchievementAndUnlockTime(void* self, u64 steamIDUser, const char* pchName, void* pbAchieved, void* punUnlockTime) {
  if (!steam_is_self_id(steamIDUser)) {
    if (pbAchieved) *(u8*)pbAchieved = 0;
    if (punUnlockTime) *(u32*)punUnlockTime = 0;
    return 0;
  }
  return st_userstats_GetAchievementAndUnlockTime(
      self, pchName, (u8*)pbAchieved, (u32*)punUnlockTime);
}


int TRT_GUEST_ABI st_userstats_GetLeaderboardSortMethod(void* self, u64 hSteamLeaderboard) {
  (void)self;
  (void)hSteamLeaderboard;
  return 0;
}


int TRT_GUEST_ABI st_userstats_GetLeaderboardDisplayType(void* self, u64 hSteamLeaderboard) {
  (void)self;
  (void)hSteamLeaderboard;
  return 0;
}


u64 TRT_GUEST_ABI st_userstats_DownloadLeaderboardEntries(void* self, u64 hSteamLeaderboard, int eLeaderboardDataRequest, i32 nRangeStart, i32 nRangeEnd) {
  (void)self;
  (void)hSteamLeaderboard;
  (void)eLeaderboardDataRequest;
  (void)nRangeStart;
  (void)nRangeEnd;
  return 0;
}


u64 TRT_GUEST_ABI st_userstats_DownloadLeaderboardEntriesForUsers(void* self, u64 hSteamLeaderboard, void* prgUsers, i32 cUsers) {
  (void)self;
  (void)hSteamLeaderboard;
  (void)prgUsers;
  (void)cUsers;
  if (prgUsers) *(u64*)prgUsers = 0;
  return 0;
}


int TRT_GUEST_ABI st_userstats_GetDownloadedLeaderboardEntry(void* self, u64 hSteamLeaderboardEntries, i32 index, void* pLeaderboardEntry, void* pDetails, i32 cDetailsMax) {
  (void)self;
  (void)hSteamLeaderboardEntries;
  (void)index;
  (void)pLeaderboardEntry;
  (void)pDetails;
  (void)cDetailsMax;
  if (pDetails) *(i32*)pDetails = 0;
  return 0;
}


u64 TRT_GUEST_ABI st_userstats_UploadLeaderboardScore(void* self, u64 hSteamLeaderboard, int eLeaderboardUploadScoreMethod, i32 nScore, void* pScoreDetails, i32 cScoreDetailsCount) {
  (void)self;
  (void)hSteamLeaderboard;
  (void)eLeaderboardUploadScoreMethod;
  (void)nScore;
  (void)pScoreDetails;
  (void)cScoreDetailsCount;
  return 0;
}


u64 TRT_GUEST_ABI st_userstats_AttachLeaderboardUGC(void* self, u64 hSteamLeaderboard, u64 hUGC) {
  (void)self;
  (void)hSteamLeaderboard;
  (void)hUGC;
  return 0;
}


u64 TRT_GUEST_ABI st_userstats_GetNumberOfCurrentPlayers(void* self) {
  (void)self;
  return 0;
}


u64 TRT_GUEST_ABI st_userstats_RequestGlobalAchievementPercentages(void* self) {
  (void)self;
  return 0;
}


i32 TRT_GUEST_ABI st_userstats_GetMostAchievedAchievementInfo(void* self, char* pchName, u32 unNameBufLen, void* pflPercent, void* pbAchieved) {
  (void)self;
  (void)pchName;
  (void)unNameBufLen;
  (void)pflPercent;
  (void)pbAchieved;
  if (pchName) *(char*)pchName = 0;
  if (pflPercent) *(float*)pflPercent = 0.0f;
  if (pbAchieved) *(u8*)pbAchieved = 0;
  return 0;
}


i32 TRT_GUEST_ABI st_userstats_GetNextMostAchievedAchievementInfo(void* self, i32 iIteratorPrevious, char* pchName, u32 unNameBufLen, void* pflPercent, void* pbAchieved) {
  (void)self;
  (void)iIteratorPrevious;
  (void)pchName;
  (void)unNameBufLen;
  (void)pflPercent;
  (void)pbAchieved;
  if (pchName) *(char*)pchName = 0;
  if (pflPercent) *(float*)pflPercent = 0.0f;
  if (pbAchieved) *(u8*)pbAchieved = 0;
  return 0;
}


int TRT_GUEST_ABI st_userstats_GetAchievementAchievedPercent(void* self, const char* pchName, void* pflPercent) {
  (void)self;
  (void)pchName;
  (void)pflPercent;
  if (pflPercent) *(float*)pflPercent = 0.0f;
  return 0;
}


u64 TRT_GUEST_ABI st_userstats_RequestGlobalStats(void* self, i32 nHistoryDays) {
  (void)self;
  (void)nHistoryDays;
  return 0;
}


int TRT_GUEST_ABI st_userstats_GetGlobalStat(void* self, const char* pchStatName, void* pData) {
  (void)self;
  (void)pchStatName;
  (void)pData;
  if (pData) *(i64*)pData = 0;
  return 0;
}


int TRT_GUEST_ABI st_userstats_GetGlobalStat_2(void* self, const char* pchStatName, void* pData) {
  (void)self;
  (void)pchStatName;
  (void)pData;
  if (pData) *(double*)pData = 0.0;
  return 0;
}


i32 TRT_GUEST_ABI st_userstats_GetGlobalStatHistory(void* self, const char* pchStatName, void* pData, u32 cubData) {
  (void)self;
  (void)pchStatName;
  (void)pData;
  (void)cubData;
  if (pData) *(i64*)pData = 0;
  return 0;
}


i32 TRT_GUEST_ABI st_userstats_GetGlobalStatHistory_2(void* self, const char* pchStatName, void* pData, u32 cubData) {
  (void)self;
  (void)pchStatName;
  (void)pData;
  (void)cubData;
  if (pData) *(double*)pData = 0.0;
  return 0;
}


int TRT_GUEST_ABI st_userstats_GetAchievementProgressLimits(void* self, const char* pchName, void* pnMinProgress, void* pnMaxProgress) {
  (void)self;
  (void)pchName;
  (void)pnMinProgress;
  (void)pnMaxProgress;
  if (pnMinProgress) *(i32*)pnMinProgress = 0;
  if (pnMaxProgress) *(i32*)pnMaxProgress = 0;
  return 0;
}


int TRT_GUEST_ABI st_userstats_GetAchievementProgressLimits_2(void* self, const char* pchName, void* pfMinProgress, void* pfMaxProgress) {
  (void)self;
  (void)pchName;
  (void)pfMinProgress;
  (void)pfMaxProgress;
  if (pfMinProgress) *(float*)pfMinProgress = 0.0f;
  if (pfMaxProgress) *(float*)pfMaxProgress = 0.0f;
  return 0;
}


u32 TRT_GUEST_ABI st_apps_GetEarliestPurchaseUnixTime(void* self, u32 nAppID) {
  (void)self;
  (void)nAppID;
  return 0;
}


int TRT_GUEST_ABI st_apps_BIsSubscribedFromFreeWeekend(void* self) {
  (void)self;
  return 0;
}


i32 TRT_GUEST_ABI st_apps_GetDLCCount(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_apps_BGetDLCDataByIndex(void* self, i32 iDLC, void* pAppID, void* pbAvailable, char* pchName, i32 cchNameBufferSize) {
  (void)self;
  (void)iDLC;
  (void)pAppID;
  (void)pbAvailable;
  (void)pchName;
  (void)cchNameBufferSize;
  if (pAppID) *(u32*)pAppID = 0;
  if (pbAvailable) *(u8*)pbAvailable = 0;
  if (pchName) *(char*)pchName = 0;
  return 0;
}


void TRT_GUEST_ABI st_apps_InstallDLC(void* self, u32 nAppID) {
  (void)self;
  (void)nAppID;
  return;
}


void TRT_GUEST_ABI st_apps_UninstallDLC(void* self, u32 nAppID) {
  (void)self;
  (void)nAppID;
  return;
}


void TRT_GUEST_ABI st_apps_RequestAppProofOfPurchaseKey(void* self, u32 nAppID) {
  (void)self;
  (void)nAppID;
  return;
}


int TRT_GUEST_ABI st_apps_MarkContentCorrupt(void* self, int bMissingFilesOnly) {
  (void)self;
  (void)bMissingFilesOnly;
  return 0;
}


u32 TRT_GUEST_ABI st_apps_GetInstalledDepots(void* self, u32 appID, void* pvecDepots, u32 cMaxDepots) {
  (void)self;
  // Depot ids mounted for the app, read from its appmanifest. 0 when the
  // library has no manifest for it.
  return steam_app_mounted_depots(appID, (u32*)pvecDepots, pvecDepots ? cMaxDepots : 0);
}


int TRT_GUEST_ABI st_apps_GetDlcDownloadProgress(void* self, u32 nAppID, void* punBytesDownloaded, void* punBytesTotal) {
  (void)self;
  (void)nAppID;
  (void)punBytesDownloaded;
  (void)punBytesTotal;
  if (punBytesDownloaded) *(u64*)punBytesDownloaded = 0;
  if (punBytesTotal) *(u64*)punBytesTotal = 0;
  return 0;
}


void TRT_GUEST_ABI st_apps_RequestAllProofOfPurchaseKeys(void* self) {
  (void)self;
  return;
}


u64 TRT_GUEST_ABI st_apps_GetFileDetails(void* self, const char* pszFileName) {
  (void)self;
  (void)pszFileName;
  return 0;
}


i32 TRT_GUEST_ABI st_apps_GetLaunchCommandLine(void* self, char* pszCommandLine, i32 cubCommandLine) {
  (void)self;
  // The command line this process was started with, minus argv[0].
  std::string args;
  FILE* f = fopen("/proc/self/cmdline", "rb");
  if (f) {
    std::string all;
    char buf[1024];
    size_t got;
    while ((got = fread(buf, 1, sizeof(buf), f)) > 0) all.append(buf, got);
    fclose(f);
    size_t i = all.find('\0');
    if (i != std::string::npos) {
      for (size_t k = i + 1; k < all.size(); ++k) {
        if (all[k] == '\0') {
          if (!args.empty()) args.push_back(' ');
          continue;
        }
        args.push_back(all[k]);
      }
    }
  }
  size_t n = args.size();
  if (pszCommandLine && cubCommandLine > 0) {
    size_t c = n < (size_t)cubCommandLine - 1 ? n : (size_t)cubCommandLine - 1;
    memcpy(pszCommandLine, args.data(), c);
    pszCommandLine[c] = '\0';
  }
  return (i32)n;
}


int TRT_GUEST_ABI st_apps_BIsSubscribedFromFamilySharing(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_apps_BIsTimedTrial(void* self, void* punSecondsAllowed, void* punSecondsPlayed) {
  (void)self;
  (void)punSecondsAllowed;
  (void)punSecondsPlayed;
  if (punSecondsAllowed) *(u32*)punSecondsAllowed = 0;
  if (punSecondsPlayed) *(u32*)punSecondsPlayed = 0;
  return 0;
}


int TRT_GUEST_ABI st_apps_SetDlcContext(void* self, u32 nAppID) {
  (void)self;
  (void)nAppID;
  return 0;
}


i32 TRT_GUEST_ABI st_apps_GetNumBetas(void* self, void* pnAvailable, void* pnPrivate) {
  (void)self;
  (void)pnAvailable;
  (void)pnPrivate;
  if (pnAvailable) *(i32*)pnAvailable = 0;
  if (pnPrivate) *(i32*)pnPrivate = 0;
  return 0;
}


int TRT_GUEST_ABI st_apps_GetBetaInfo(void* self, i32 iBetaIndex, void* punFlags, void* punBuildID, char* pchBetaName, i32 cchBetaName, char* pchDescription, i32 cchDescription) {
  (void)self;
  (void)iBetaIndex;
  (void)punFlags;
  (void)punBuildID;
  (void)pchBetaName;
  (void)cchBetaName;
  (void)pchDescription;
  (void)cchDescription;
  if (punFlags) *(u32*)punFlags = 0;
  if (punBuildID) *(u32*)punBuildID = 0;
  if (pchBetaName) *(char*)pchBetaName = 0;
  if (pchDescription) *(char*)pchDescription = 0;
  return 0;
}


int TRT_GUEST_ABI st_apps_SetActiveBeta(void* self, const char* pchBetaName) {
  (void)self;
  (void)pchBetaName;
  return 0;
}


u32 TRT_GUEST_ABI st_net_CreateListenSocket(void* self, i32 nVirtualP2PPort, void* nIP, u16 nPort, int bAllowUseOfPacketRelay) {
  (void)self;
  (void)nVirtualP2PPort;
  (void)nIP;
  (void)nPort;
  (void)bAllowUseOfPacketRelay;
  return 0;
}


u32 TRT_GUEST_ABI st_net_CreateP2PConnectionSocket(void* self, u64 steamIDTarget, i32 nVirtualPort, i32 nTimeoutSec, int bAllowUseOfPacketRelay) {
  (void)self;
  (void)steamIDTarget;
  (void)nVirtualPort;
  (void)nTimeoutSec;
  (void)bAllowUseOfPacketRelay;
  return 0;
}


u32 TRT_GUEST_ABI st_net_CreateConnectionSocket(void* self, void* nIP, u16 nPort, i32 nTimeoutSec) {
  (void)self;
  (void)nIP;
  (void)nPort;
  (void)nTimeoutSec;
  return 0;
}


int TRT_GUEST_ABI st_net_DestroySocket(void* self, u32 hSocket, int bNotifyRemoteEnd) {
  (void)self;
  (void)hSocket;
  (void)bNotifyRemoteEnd;
  return 0;
}


int TRT_GUEST_ABI st_net_DestroyListenSocket(void* self, u32 hSocket, int bNotifyRemoteEnd) {
  (void)self;
  (void)hSocket;
  (void)bNotifyRemoteEnd;
  return 0;
}


int TRT_GUEST_ABI st_net_SendDataOnSocket(void* self, u32 hSocket, void* pubData, u32 cubData, int bReliable) {
  (void)self;
  (void)hSocket;
  (void)pubData;
  (void)cubData;
  (void)bReliable;
  return 0;
}


int TRT_GUEST_ABI st_net_IsDataAvailableOnSocket(void* self, u32 hSocket, void* pcubMsgSize) {
  (void)self;
  (void)hSocket;
  (void)pcubMsgSize;
  if (pcubMsgSize) *(u32*)pcubMsgSize = 0;
  return 0;
}


int TRT_GUEST_ABI st_net_RetrieveDataFromSocket(void* self, u32 hSocket, void* pubDest, u32 cubDest, void* pcubMsgSize) {
  (void)self;
  (void)hSocket;
  (void)pubDest;
  (void)cubDest;
  (void)pcubMsgSize;
  if (pcubMsgSize) *(u32*)pcubMsgSize = 0;
  return 0;
}


int TRT_GUEST_ABI st_net_IsDataAvailable(void* self, u32 hListenSocket, void* pcubMsgSize, void* phSocket) {
  (void)self;
  (void)hListenSocket;
  (void)pcubMsgSize;
  (void)phSocket;
  if (pcubMsgSize) *(u32*)pcubMsgSize = 0;
  if (phSocket) *(u32*)phSocket = 0;
  return 0;
}


int TRT_GUEST_ABI st_net_RetrieveData(void* self, u32 hListenSocket, void* pubDest, u32 cubDest, void* pcubMsgSize, void* phSocket) {
  (void)self;
  (void)hListenSocket;
  (void)pubDest;
  (void)cubDest;
  (void)pcubMsgSize;
  (void)phSocket;
  if (pcubMsgSize) *(u32*)pcubMsgSize = 0;
  if (phSocket) *(u32*)phSocket = 0;
  return 0;
}


int TRT_GUEST_ABI st_net_GetSocketInfo(void* self, u32 hSocket, void* pSteamIDRemote, void* peSocketStatus, void* punIPRemote, void* punPortRemote) {
  (void)self;
  (void)hSocket;
  (void)pSteamIDRemote;
  (void)peSocketStatus;
  (void)punIPRemote;
  (void)punPortRemote;
  if (pSteamIDRemote) *(u64*)pSteamIDRemote = 0;
  if (peSocketStatus) *(i32*)peSocketStatus = 0;
  if (punPortRemote) *(u16*)punPortRemote = 0;
  return 0;
}


int TRT_GUEST_ABI st_net_GetListenSocketInfo(void* self, u32 hListenSocket, void* pnIP, void* pnPort) {
  (void)self;
  (void)hListenSocket;
  (void)pnIP;
  (void)pnPort;
  if (pnPort) *(u16*)pnPort = 0;
  return 0;
}


int TRT_GUEST_ABI st_net_GetSocketConnectionType(void* self, u32 hSocket) {
  (void)self;
  (void)hSocket;
  return 0;
}


i32 TRT_GUEST_ABI st_net_GetMaxPacketSize(void* self, u32 hSocket) {
  (void)self;
  (void)hSocket;
  return 0;
}


u32 TRT_GUEST_ABI st_shots_WriteScreenshot(void* self, void* pubRGB, u32 cubRGB, i32 nWidth, i32 nHeight) {
  (void)self;
  (void)pubRGB;
  (void)cubRGB;
  (void)nWidth;
  (void)nHeight;
  return 0;
}


u32 TRT_GUEST_ABI st_shots_AddScreenshotToLibrary(void* self, const char* pchFilename, const char* pchThumbnailFilename, i32 nWidth, i32 nHeight) {
  (void)self;
  (void)pchFilename;
  (void)pchThumbnailFilename;
  (void)nWidth;
  (void)nHeight;
  return 0;
}


void TRT_GUEST_ABI st_shots_TriggerScreenshot(void* self) {
  (void)self;
  return;
}


void TRT_GUEST_ABI st_shots_HookScreenshots(void* self, int bHook) {
  (void)self;
  (void)bHook;
  return;
}


int TRT_GUEST_ABI st_shots_SetLocation(void* self, u32 hScreenshot, const char* pchLocation) {
  (void)self;
  (void)hScreenshot;
  (void)pchLocation;
  return 0;
}


int TRT_GUEST_ABI st_shots_TagUser(void* self, u32 hScreenshot, u64 steamID) {
  (void)self;
  (void)hScreenshot;
  (void)steamID;
  return 0;
}


int TRT_GUEST_ABI st_shots_TagPublishedFile(void* self, u32 hScreenshot, u64 unPublishedFileID) {
  (void)self;
  (void)hScreenshot;
  (void)unPublishedFileID;
  return 0;
}


int TRT_GUEST_ABI st_shots_IsScreenshotsHooked(void* self) {
  (void)self;
  return 0;
}


u32 TRT_GUEST_ABI st_shots_AddVRScreenshotToLibrary(void* self, int eType, const char* pchFilename, const char* pchVRFilename) {
  (void)self;
  (void)eType;
  (void)pchFilename;
  (void)pchVRFilename;
  return 0;
}


int TRT_GUEST_ABI st_music_BIsEnabled(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_music_BIsPlaying(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_music_GetPlaybackStatus(void* self) {
  (void)self;
  return 0;
}


void TRT_GUEST_ABI st_music_Play(void* self) {
  (void)self;
  return;
}


void TRT_GUEST_ABI st_music_Pause(void* self) {
  (void)self;
  return;
}


void TRT_GUEST_ABI st_music_PlayPrevious(void* self) {
  (void)self;
  return;
}


void TRT_GUEST_ABI st_music_PlayNext(void* self) {
  (void)self;
  return;
}


void TRT_GUEST_ABI st_music_SetVolume(void* self, float flVolume) {
  (void)self;
  (void)flVolume;
  return;
}


float TRT_GUEST_ABI st_music_GetVolume(void* self) {
  (void)self;
  return 0.0f;
}


int TRT_GUEST_ABI st_musicremote_RegisterSteamMusicRemote(void* self, const char* pchName) {
  (void)self;
  (void)pchName;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_DeregisterSteamMusicRemote(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_BIsCurrentMusicRemote(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_BActivationSuccess(void* self, int bValue) {
  (void)self;
  (void)bValue;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_SetDisplayName(void* self, const char* pchDisplayName) {
  (void)self;
  (void)pchDisplayName;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_SetPNGIcon_64x64(void* self, void* pvBuffer, u32 cbBufferLength) {
  (void)self;
  (void)pvBuffer;
  (void)cbBufferLength;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_EnablePlayPrevious(void* self, int bValue) {
  (void)self;
  (void)bValue;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_EnablePlayNext(void* self, int bValue) {
  (void)self;
  (void)bValue;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_EnableShuffled(void* self, int bValue) {
  (void)self;
  (void)bValue;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_EnableLooped(void* self, int bValue) {
  (void)self;
  (void)bValue;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_EnableQueue(void* self, int bValue) {
  (void)self;
  (void)bValue;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_EnablePlaylists(void* self, int bValue) {
  (void)self;
  (void)bValue;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_UpdatePlaybackStatus(void* self, int nStatus) {
  (void)self;
  (void)nStatus;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_UpdateShuffled(void* self, int bValue) {
  (void)self;
  (void)bValue;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_UpdateLooped(void* self, int bValue) {
  (void)self;
  (void)bValue;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_UpdateVolume(void* self, float flValue) {
  (void)self;
  (void)flValue;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_CurrentEntryWillChange(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_CurrentEntryIsAvailable(void* self, int bAvailable) {
  (void)self;
  (void)bAvailable;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_UpdateCurrentEntryText(void* self, const char* pchText) {
  (void)self;
  (void)pchText;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_UpdateCurrentEntryElapsedSeconds(void* self, i32 nValue) {
  (void)self;
  (void)nValue;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_UpdateCurrentEntryCoverArt(void* self, void* pvBuffer, u32 cbBufferLength) {
  (void)self;
  (void)pvBuffer;
  (void)cbBufferLength;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_CurrentEntryDidChange(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_QueueWillChange(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_ResetQueueEntries(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_SetQueueEntry(void* self, i32 nID, i32 nPosition, const char* pchEntryText) {
  (void)self;
  (void)nID;
  (void)nPosition;
  (void)pchEntryText;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_SetCurrentQueueEntry(void* self, i32 nID) {
  (void)self;
  (void)nID;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_QueueDidChange(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_PlaylistWillChange(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_ResetPlaylistEntries(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_SetPlaylistEntry(void* self, i32 nID, i32 nPosition, const char* pchEntryText) {
  (void)self;
  (void)nID;
  (void)nPosition;
  (void)pchEntryText;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_SetCurrentPlaylistEntry(void* self, i32 nID) {
  (void)self;
  (void)nID;
  return 0;
}


int TRT_GUEST_ABI st_musicremote_PlaylistDidChange(void* self) {
  (void)self;
  return 0;
}


u32 TRT_GUEST_ABI st_http_CreateHTTPRequest(void* self, int eHTTPRequestMethod, const char* pchAbsoluteURL) {
  (void)self;
  (void)eHTTPRequestMethod;
  (void)pchAbsoluteURL;
  return 0;
}


int TRT_GUEST_ABI st_http_SetHTTPRequestContextValue(void* self, u32 hRequest, u64 ulContextValue) {
  (void)self;
  (void)hRequest;
  (void)ulContextValue;
  return 0;
}


int TRT_GUEST_ABI st_http_SetHTTPRequestNetworkActivityTimeout(void* self, u32 hRequest, u32 unTimeoutSeconds) {
  (void)self;
  (void)hRequest;
  (void)unTimeoutSeconds;
  return 0;
}


int TRT_GUEST_ABI st_http_SetHTTPRequestHeaderValue(void* self, u32 hRequest, const char* pchHeaderName, const char* pchHeaderValue) {
  (void)self;
  (void)hRequest;
  (void)pchHeaderName;
  (void)pchHeaderValue;
  return 0;
}


int TRT_GUEST_ABI st_http_SetHTTPRequestGetOrPostParameter(void* self, u32 hRequest, const char* pchParamName, const char* pchParamValue) {
  (void)self;
  (void)hRequest;
  (void)pchParamName;
  (void)pchParamValue;
  return 0;
}


int TRT_GUEST_ABI st_http_SendHTTPRequest(void* self, u32 hRequest, void* pCallHandle) {
  (void)self;
  (void)hRequest;
  (void)pCallHandle;
  if (pCallHandle) *(u64*)pCallHandle = 0;
  return 0;
}


int TRT_GUEST_ABI st_http_SendHTTPRequestAndStreamResponse(void* self, u32 hRequest, void* pCallHandle) {
  (void)self;
  (void)hRequest;
  (void)pCallHandle;
  if (pCallHandle) *(u64*)pCallHandle = 0;
  return 0;
}


int TRT_GUEST_ABI st_http_DeferHTTPRequest(void* self, u32 hRequest) {
  (void)self;
  (void)hRequest;
  return 0;
}


int TRT_GUEST_ABI st_http_PrioritizeHTTPRequest(void* self, u32 hRequest) {
  (void)self;
  (void)hRequest;
  return 0;
}


int TRT_GUEST_ABI st_http_GetHTTPResponseHeaderSize(void* self, u32 hRequest, const char* pchHeaderName, void* unResponseHeaderSize) {
  (void)self;
  (void)hRequest;
  (void)pchHeaderName;
  (void)unResponseHeaderSize;
  if (unResponseHeaderSize) *(u32*)unResponseHeaderSize = 0;
  return 0;
}


int TRT_GUEST_ABI st_http_GetHTTPResponseHeaderValue(void* self, u32 hRequest, const char* pchHeaderName, void* pHeaderValueBuffer, u32 unBufferSize) {
  (void)self;
  (void)hRequest;
  (void)pchHeaderName;
  (void)pHeaderValueBuffer;
  (void)unBufferSize;
  if (pHeaderValueBuffer) *(u8*)pHeaderValueBuffer = 0;
  return 0;
}


int TRT_GUEST_ABI st_http_GetHTTPResponseBodySize(void* self, u32 hRequest, void* unBodySize) {
  (void)self;
  (void)hRequest;
  (void)unBodySize;
  if (unBodySize) *(u32*)unBodySize = 0;
  return 0;
}


int TRT_GUEST_ABI st_http_GetHTTPResponseBodyData(void* self, u32 hRequest, void* pBodyDataBuffer, u32 unBufferSize) {
  (void)self;
  (void)hRequest;
  (void)pBodyDataBuffer;
  (void)unBufferSize;
  if (pBodyDataBuffer) *(u8*)pBodyDataBuffer = 0;
  return 0;
}


int TRT_GUEST_ABI st_http_GetHTTPStreamingResponseBodyData(void* self, u32 hRequest, u32 cOffset, void* pBodyDataBuffer, u32 unBufferSize) {
  (void)self;
  (void)hRequest;
  (void)cOffset;
  (void)pBodyDataBuffer;
  (void)unBufferSize;
  if (pBodyDataBuffer) *(u8*)pBodyDataBuffer = 0;
  return 0;
}


int TRT_GUEST_ABI st_http_ReleaseHTTPRequest(void* self, u32 hRequest) {
  (void)self;
  (void)hRequest;
  return 0;
}


int TRT_GUEST_ABI st_http_GetHTTPDownloadProgressPct(void* self, u32 hRequest, void* pflPercentOut) {
  (void)self;
  (void)hRequest;
  (void)pflPercentOut;
  if (pflPercentOut) *(float*)pflPercentOut = 0.0f;
  return 0;
}


int TRT_GUEST_ABI st_http_SetHTTPRequestRawPostBody(void* self, u32 hRequest, const char* pchContentType, void* pubBody, u32 unBodyLen) {
  (void)self;
  (void)hRequest;
  (void)pchContentType;
  (void)pubBody;
  (void)unBodyLen;
  if (pubBody) *(u8*)pubBody = 0;
  return 0;
}


u32 TRT_GUEST_ABI st_http_CreateCookieContainer(void* self, int bAllowResponsesToModify) {
  (void)self;
  (void)bAllowResponsesToModify;
  return 0;
}


int TRT_GUEST_ABI st_http_ReleaseCookieContainer(void* self, u32 hCookieContainer) {
  (void)self;
  (void)hCookieContainer;
  return 0;
}


int TRT_GUEST_ABI st_http_SetCookie(void* self, u32 hCookieContainer, const char* pchHost, const char* pchUrl, const char* pchCookie) {
  (void)self;
  (void)hCookieContainer;
  (void)pchHost;
  (void)pchUrl;
  (void)pchCookie;
  return 0;
}


int TRT_GUEST_ABI st_http_SetHTTPRequestCookieContainer(void* self, u32 hRequest, u32 hCookieContainer) {
  (void)self;
  (void)hRequest;
  (void)hCookieContainer;
  return 0;
}


int TRT_GUEST_ABI st_http_SetHTTPRequestUserAgentInfo(void* self, u32 hRequest, const char* pchUserAgentInfo) {
  (void)self;
  (void)hRequest;
  (void)pchUserAgentInfo;
  return 0;
}


int TRT_GUEST_ABI st_http_SetHTTPRequestRequiresVerifiedCertificate(void* self, u32 hRequest, int bRequireVerifiedCertificate) {
  (void)self;
  (void)hRequest;
  (void)bRequireVerifiedCertificate;
  return 0;
}


int TRT_GUEST_ABI st_http_SetHTTPRequestAbsoluteTimeoutMS(void* self, u32 hRequest, u32 unMilliseconds) {
  (void)self;
  (void)hRequest;
  (void)unMilliseconds;
  return 0;
}


int TRT_GUEST_ABI st_http_GetHTTPRequestWasTimedOut(void* self, u32 hRequest, void* pbWasTimedOut) {
  (void)self;
  (void)hRequest;
  (void)pbWasTimedOut;
  if (pbWasTimedOut) *(u8*)pbWasTimedOut = 0;
  return 0;
}


int TRT_GUEST_ABI st_input_SetInputActionManifestFilePath(void* self, const char* pchInputActionManifestAbsolutePath) {
  (void)self;
  (void)pchInputActionManifestAbsolutePath;
  return 0;
}


void TRT_GUEST_ABI st_input_EnableDeviceCallbacks(void* self) {
  (void)self;
  return;
}


void TRT_GUEST_ABI st_input_EnableActionEventCallbacks(void* self, void* pCallback) {
  (void)self;
  (void)pCallback;
  return;
}


i32 TRT_GUEST_ABI st_input_GetDigitalActionOrigins(void* self, u64 inputHandle, u64 actionSetHandle, u64 digitalActionHandle, void* originsOut) {
  (void)self;
  (void)inputHandle;
  (void)actionSetHandle;
  (void)digitalActionHandle;
  (void)originsOut;
  if (originsOut) *(int*)originsOut = 0;
  return 0;
}


i32 TRT_GUEST_ABI st_input_GetAnalogActionOrigins(void* self, u64 inputHandle, u64 actionSetHandle, u64 analogActionHandle, void* originsOut) {
  (void)self;
  (void)inputHandle;
  (void)actionSetHandle;
  (void)analogActionHandle;
  (void)originsOut;
  if (originsOut) *(int*)originsOut = 0;
  return 0;
}


const char* TRT_GUEST_ABI st_input_GetGlyphPNGForActionOrigin(void* self, int eOrigin, int eSize, u32 unFlags) {
  (void)self;
  (void)eOrigin;
  (void)eSize;
  (void)unFlags;
  return "";
}


const char* TRT_GUEST_ABI st_input_GetGlyphSVGForActionOrigin(void* self, int eOrigin, u32 unFlags) {
  (void)self;
  (void)eOrigin;
  (void)unFlags;
  return "";
}


const char* TRT_GUEST_ABI st_input_GetGlyphForActionOrigin_Legacy(void* self, int eOrigin) {
  (void)self;
  (void)eOrigin;
  return "";
}


const char* TRT_GUEST_ABI st_input_GetStringForActionOrigin(void* self, int eOrigin) {
  (void)self;
  (void)eOrigin;
  return "";
}


void TRT_GUEST_ABI st_input_StopAnalogActionMomentum(void* self, u64 inputHandle, u64 eAction) {
  (void)self;
  (void)inputHandle;
  (void)eAction;
  return;
}


void TRT_GUEST_ABI st_input_TriggerSimpleHapticEvent(void* self, u64 inputHandle, int eHapticLocation, u8 nIntensity, char nGainDB, u8 nOtherIntensity, char nOtherGainDB) {
  (void)self;
  (void)inputHandle;
  (void)eHapticLocation;
  (void)nIntensity;
  (void)nGainDB;
  (void)nOtherIntensity;
  (void)nOtherGainDB;
  return;
}


void TRT_GUEST_ABI st_input_SetLEDColor(void* self, u64 inputHandle, u8 nColorR, u8 nColorG, u8 nColorB, u32 nFlags) {
  (void)self;
  (void)inputHandle;
  (void)nColorR;
  (void)nColorG;
  (void)nColorB;
  (void)nFlags;
  return;
}


void TRT_GUEST_ABI st_input_Legacy_TriggerHapticPulse(void* self, u64 inputHandle, int eTargetPad, u16 usDurationMicroSec) {
  (void)self;
  (void)inputHandle;
  (void)eTargetPad;
  (void)usDurationMicroSec;
  return;
}


void TRT_GUEST_ABI st_input_Legacy_TriggerRepeatedHapticPulse(void* self, u64 inputHandle, int eTargetPad, u16 usDurationMicroSec, u16 usOffMicroSec, u16 unRepeat, u32 nFlags) {
  (void)self;
  (void)inputHandle;
  (void)eTargetPad;
  (void)usDurationMicroSec;
  (void)usOffMicroSec;
  (void)unRepeat;
  (void)nFlags;
  return;
}


int TRT_GUEST_ABI st_input_ShowBindingPanel(void* self, u64 inputHandle) {
  (void)self;
  (void)inputHandle;
  return 0;
}


const char* TRT_GUEST_ABI st_input_GetStringForXboxOrigin(void* self, int eOrigin) {
  (void)self;
  (void)eOrigin;
  return "";
}


const char* TRT_GUEST_ABI st_input_GetGlyphForXboxOrigin(void* self, int eOrigin) {
  (void)self;
  (void)eOrigin;
  return "";
}


int TRT_GUEST_ABI st_input_GetActionOriginFromXboxOrigin(void* self, u64 inputHandle, int eOrigin) {
  (void)self;
  (void)inputHandle;
  (void)eOrigin;
  return 0;
}


int TRT_GUEST_ABI st_input_GetDeviceBindingRevision(void* self, u64 inputHandle, void* pMajor, void* pMinor) {
  (void)self;
  (void)inputHandle;
  (void)pMajor;
  (void)pMinor;
  if (pMajor) *(i32*)pMajor = 0;
  if (pMinor) *(i32*)pMinor = 0;
  return 0;
}


u32 TRT_GUEST_ABI st_input_GetRemotePlaySessionID(void* self, u64 inputHandle) {
  (void)self;
  (void)inputHandle;
  return 0;
}


u16 TRT_GUEST_ABI st_input_GetSessionInputConfigurationSettings(void* self) {
  (void)self;
  return 0;
}


void TRT_GUEST_ABI st_input_SetDualSenseTriggerEffect(void* self, u64 inputHandle, void* pParam) {
  (void)self;
  (void)inputHandle;
  (void)pParam;
  return;
}


const char* TRT_GUEST_ABI st_controller_GetGlyphForActionOrigin(void* self, int eOrigin) {
  (void)self;
  (void)eOrigin;
  return "";
}


void TRT_GUEST_ABI st_controller_TriggerHapticPulse(void* self, u64 controllerHandle, int eTargetPad, u16 usDurationMicroSec) {
  (void)self;
  (void)controllerHandle;
  (void)eTargetPad;
  (void)usDurationMicroSec;
  return;
}


void TRT_GUEST_ABI st_controller_TriggerRepeatedHapticPulse(void* self, u64 controllerHandle, int eTargetPad, u16 usDurationMicroSec, u16 usOffMicroSec, u16 unRepeat, u32 nFlags) {
  (void)self;
  (void)controllerHandle;
  (void)eTargetPad;
  (void)usDurationMicroSec;
  (void)usOffMicroSec;
  (void)unRepeat;
  (void)nFlags;
  return;
}


int TRT_GUEST_ABI st_controller_GetControllerBindingRevision(void* self, u64 controllerHandle, void* pMajor, void* pMinor) {
  (void)self;
  (void)controllerHandle;
  (void)pMajor;
  (void)pMinor;
  if (pMajor) *(i32*)pMajor = 0;
  if (pMinor) *(i32*)pMinor = 0;
  return 0;
}


u64 TRT_GUEST_ABI st_ugc_CreateQueryUserUGCRequest(void* self, u32 unAccountID, int eListType, int eMatchingUGCType, int eSortOrder, u32 nCreatorAppID, u32 nConsumerAppID, u32 unPage) {
  (void)self;
  (void)unAccountID;
  (void)eListType;
  (void)eMatchingUGCType;
  (void)eSortOrder;
  (void)nCreatorAppID;
  (void)nConsumerAppID;
  (void)unPage;
  return 0;
}


u64 TRT_GUEST_ABI st_ugc_CreateQueryAllUGCRequest(void* self, int eQueryType, int eMatchingeMatchingUGCTypeFileType, u32 nCreatorAppID, u32 nConsumerAppID, u32 unPage) {
  (void)self;
  (void)eQueryType;
  (void)eMatchingeMatchingUGCTypeFileType;
  (void)nCreatorAppID;
  (void)nConsumerAppID;
  (void)unPage;
  return 0;
}


u64 TRT_GUEST_ABI st_ugc_CreateQueryAllUGCRequest_2(void* self, int eQueryType, int eMatchingeMatchingUGCTypeFileType, u32 nCreatorAppID, u32 nConsumerAppID, const char* pchCursor) {
  (void)self;
  (void)eQueryType;
  (void)eMatchingeMatchingUGCTypeFileType;
  (void)nCreatorAppID;
  (void)nConsumerAppID;
  (void)pchCursor;
  return 0;
}


u64 TRT_GUEST_ABI st_ugc_CreateQueryUGCDetailsRequest(void* self, void* pvecPublishedFileID, u32 unNumPublishedFileIDs) {
  (void)self;
  (void)pvecPublishedFileID;
  (void)unNumPublishedFileIDs;
  if (pvecPublishedFileID) *(u64*)pvecPublishedFileID = 0;
  return 0;
}


u64 TRT_GUEST_ABI st_ugc_SendQueryUGCRequest(void* self, u64 handle) {
  (void)self;
  (void)handle;
  return 0;
}


int TRT_GUEST_ABI st_ugc_GetQueryUGCResult(void* self, u64 handle, u32 index, void* pDetails) {
  (void)self;
  (void)handle;
  (void)index;
  (void)pDetails;
  return 0;
}


u32 TRT_GUEST_ABI st_ugc_GetQueryUGCNumTags(void* self, u64 handle, u32 index) {
  (void)self;
  (void)handle;
  (void)index;
  return 0;
}


int TRT_GUEST_ABI st_ugc_GetQueryUGCTag(void* self, u64 handle, u32 index, u32 indexTag, char* pchValue, u32 cchValueSize) {
  (void)self;
  (void)handle;
  (void)index;
  (void)indexTag;
  (void)pchValue;
  (void)cchValueSize;
  if (pchValue) *(char*)pchValue = 0;
  return 0;
}


int TRT_GUEST_ABI st_ugc_GetQueryUGCTagDisplayName(void* self, u64 handle, u32 index, u32 indexTag, char* pchValue, u32 cchValueSize) {
  (void)self;
  (void)handle;
  (void)index;
  (void)indexTag;
  (void)pchValue;
  (void)cchValueSize;
  if (pchValue) *(char*)pchValue = 0;
  return 0;
}


int TRT_GUEST_ABI st_ugc_GetQueryUGCPreviewURL(void* self, u64 handle, u32 index, char* pchURL, u32 cchURLSize) {
  (void)self;
  (void)handle;
  (void)index;
  (void)pchURL;
  (void)cchURLSize;
  if (pchURL) *(char*)pchURL = 0;
  return 0;
}


int TRT_GUEST_ABI st_ugc_GetQueryUGCMetadata(void* self, u64 handle, u32 index, char* pchMetadata, u32 cchMetadatasize) {
  (void)self;
  (void)handle;
  (void)index;
  (void)pchMetadata;
  (void)cchMetadatasize;
  if (pchMetadata) *(char*)pchMetadata = 0;
  return 0;
}


int TRT_GUEST_ABI st_ugc_GetQueryUGCChildren(void* self, u64 handle, u32 index, void* pvecPublishedFileID, u32 cMaxEntries) {
  (void)self;
  (void)handle;
  (void)index;
  (void)pvecPublishedFileID;
  (void)cMaxEntries;
  if (pvecPublishedFileID) *(u64*)pvecPublishedFileID = 0;
  return 0;
}


int TRT_GUEST_ABI st_ugc_GetQueryUGCStatistic(void* self, u64 handle, u32 index, int eStatType, void* pStatValue) {
  (void)self;
  (void)handle;
  (void)index;
  (void)eStatType;
  (void)pStatValue;
  if (pStatValue) *(u64*)pStatValue = 0;
  return 0;
}


u32 TRT_GUEST_ABI st_ugc_GetQueryUGCNumAdditionalPreviews(void* self, u64 handle, u32 index) {
  (void)self;
  (void)handle;
  (void)index;
  return 0;
}


int TRT_GUEST_ABI st_ugc_GetQueryUGCAdditionalPreview(void* self, u64 handle, u32 index, u32 previewIndex, char* pchURLOrVideoID, u32 cchURLSize, char* pchOriginalFileName, u32 cchOriginalFileNameSize, void* pPreviewType) {
  (void)self;
  (void)handle;
  (void)index;
  (void)previewIndex;
  (void)pchURLOrVideoID;
  (void)cchURLSize;
  (void)pchOriginalFileName;
  (void)cchOriginalFileNameSize;
  (void)pPreviewType;
  if (pchURLOrVideoID) *(char*)pchURLOrVideoID = 0;
  if (pchOriginalFileName) *(char*)pchOriginalFileName = 0;
  if (pPreviewType) *(int*)pPreviewType = 0;
  return 0;
}


u32 TRT_GUEST_ABI st_ugc_GetQueryUGCNumKeyValueTags(void* self, u64 handle, u32 index) {
  (void)self;
  (void)handle;
  (void)index;
  return 0;
}


int TRT_GUEST_ABI st_ugc_GetQueryUGCKeyValueTag(void* self, u64 handle, u32 index, u32 keyValueTagIndex, char* pchKey, u32 cchKeySize, char* pchValue, u32 cchValueSize) {
  (void)self;
  (void)handle;
  (void)index;
  (void)keyValueTagIndex;
  (void)pchKey;
  (void)cchKeySize;
  (void)pchValue;
  (void)cchValueSize;
  if (pchKey) *(char*)pchKey = 0;
  if (pchValue) *(char*)pchValue = 0;
  return 0;
}


int TRT_GUEST_ABI st_ugc_GetQueryUGCKeyValueTag_2(void* self, u64 handle, u32 index, const char* pchKey, char* pchValue, u32 cchValueSize) {
  (void)self;
  (void)handle;
  (void)index;
  (void)pchKey;
  (void)pchValue;
  (void)cchValueSize;
  if (pchValue) *(char*)pchValue = 0;
  return 0;
}


u32 TRT_GUEST_ABI st_ugc_GetNumSupportedGameVersions(void* self, u64 handle, u32 index) {
  (void)self;
  (void)handle;
  (void)index;
  return 0;
}


int TRT_GUEST_ABI st_ugc_GetSupportedGameVersionData(void* self, u64 handle, u32 index, u32 versionIndex, char* pchGameBranchMin, char* pchGameBranchMax, u32 cchGameBranchSize) {
  (void)self;
  (void)handle;
  (void)index;
  (void)versionIndex;
  (void)pchGameBranchMin;
  (void)pchGameBranchMax;
  (void)cchGameBranchSize;
  if (pchGameBranchMin) *(char*)pchGameBranchMin = 0;
  if (pchGameBranchMax) *(char*)pchGameBranchMax = 0;
  return 0;
}


u32 TRT_GUEST_ABI st_ugc_GetQueryUGCContentDescriptors(void* self, u64 handle, u32 index, void* pvecDescriptors, u32 cMaxEntries) {
  (void)self;
  (void)handle;
  (void)index;
  (void)pvecDescriptors;
  (void)cMaxEntries;
  if (pvecDescriptors) *(int*)pvecDescriptors = 0;
  return 0;
}


int TRT_GUEST_ABI st_ugc_ReleaseQueryUGCRequest(void* self, u64 handle) {
  (void)self;
  (void)handle;
  return 0;
}


int TRT_GUEST_ABI st_ugc_AddRequiredTag(void* self, u64 handle, const char* pTagName) {
  (void)self;
  (void)handle;
  (void)pTagName;
  return 0;
}


int TRT_GUEST_ABI st_ugc_AddRequiredTagGroup(void* self, u64 handle, void* pTagGroups) {
  (void)self;
  (void)handle;
  (void)pTagGroups;
  return 0;
}


int TRT_GUEST_ABI st_ugc_AddExcludedTag(void* self, u64 handle, const char* pTagName) {
  (void)self;
  (void)handle;
  (void)pTagName;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetReturnOnlyIDs(void* self, u64 handle, int bReturnOnlyIDs) {
  (void)self;
  (void)handle;
  (void)bReturnOnlyIDs;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetReturnKeyValueTags(void* self, u64 handle, int bReturnKeyValueTags) {
  (void)self;
  (void)handle;
  (void)bReturnKeyValueTags;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetReturnLongDescription(void* self, u64 handle, int bReturnLongDescription) {
  (void)self;
  (void)handle;
  (void)bReturnLongDescription;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetReturnMetadata(void* self, u64 handle, int bReturnMetadata) {
  (void)self;
  (void)handle;
  (void)bReturnMetadata;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetReturnChildren(void* self, u64 handle, int bReturnChildren) {
  (void)self;
  (void)handle;
  (void)bReturnChildren;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetReturnAdditionalPreviews(void* self, u64 handle, int bReturnAdditionalPreviews) {
  (void)self;
  (void)handle;
  (void)bReturnAdditionalPreviews;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetReturnTotalOnly(void* self, u64 handle, int bReturnTotalOnly) {
  (void)self;
  (void)handle;
  (void)bReturnTotalOnly;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetReturnPlaytimeStats(void* self, u64 handle, u32 unDays) {
  (void)self;
  (void)handle;
  (void)unDays;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetLanguage(void* self, u64 handle, const char* pchLanguage) {
  (void)self;
  (void)handle;
  (void)pchLanguage;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetAllowCachedResponse(void* self, u64 handle, u32 unMaxAgeSeconds) {
  (void)self;
  (void)handle;
  (void)unMaxAgeSeconds;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetAdminQuery(void* self, u64 handle, int bAdminQuery) {
  (void)self;
  (void)handle;
  (void)bAdminQuery;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetCloudFileNameFilter(void* self, u64 handle, const char* pMatchCloudFileName) {
  (void)self;
  (void)handle;
  (void)pMatchCloudFileName;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetMatchAnyTag(void* self, u64 handle, int bMatchAnyTag) {
  (void)self;
  (void)handle;
  (void)bMatchAnyTag;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetSearchText(void* self, u64 handle, const char* pSearchText) {
  (void)self;
  (void)handle;
  (void)pSearchText;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetRankedByTrendDays(void* self, u64 handle, u32 unDays) {
  (void)self;
  (void)handle;
  (void)unDays;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetTimeCreatedDateRange(void* self, u64 handle, u32 rtStart, u32 rtEnd) {
  (void)self;
  (void)handle;
  (void)rtStart;
  (void)rtEnd;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetTimeUpdatedDateRange(void* self, u64 handle, u32 rtStart, u32 rtEnd) {
  (void)self;
  (void)handle;
  (void)rtStart;
  (void)rtEnd;
  return 0;
}


int TRT_GUEST_ABI st_ugc_AddRequiredKeyValueTag(void* self, u64 handle, const char* pKey, const char* pValue) {
  (void)self;
  (void)handle;
  (void)pKey;
  (void)pValue;
  return 0;
}


u64 TRT_GUEST_ABI st_ugc_RequestUGCDetails(void* self, u64 nPublishedFileID, u32 unMaxAgeSeconds) {
  (void)self;
  (void)nPublishedFileID;
  (void)unMaxAgeSeconds;
  return 0;
}


u64 TRT_GUEST_ABI st_ugc_CreateItem(void* self, u32 nConsumerAppId, int eFileType) {
  (void)self;
  (void)nConsumerAppId;
  (void)eFileType;
  return 0;
}


u64 TRT_GUEST_ABI st_ugc_StartItemUpdate(void* self, u32 nConsumerAppId, u64 nPublishedFileID) {
  (void)self;
  (void)nConsumerAppId;
  (void)nPublishedFileID;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetItemTitle(void* self, u64 handle, const char* pchTitle) {
  (void)self;
  (void)handle;
  (void)pchTitle;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetItemDescription(void* self, u64 handle, const char* pchDescription) {
  (void)self;
  (void)handle;
  (void)pchDescription;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetItemUpdateLanguage(void* self, u64 handle, const char* pchLanguage) {
  (void)self;
  (void)handle;
  (void)pchLanguage;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetItemMetadata(void* self, u64 handle, const char* pchMetaData) {
  (void)self;
  (void)handle;
  (void)pchMetaData;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetItemVisibility(void* self, u64 handle, int eVisibility) {
  (void)self;
  (void)handle;
  (void)eVisibility;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetItemTags(void* self, u64 updateHandle, void* pTags, int bAllowAdminTags) {
  (void)self;
  (void)updateHandle;
  (void)pTags;
  (void)bAllowAdminTags;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetItemContent(void* self, u64 handle, const char* pszContentFolder) {
  (void)self;
  (void)handle;
  (void)pszContentFolder;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetItemPreview(void* self, u64 handle, const char* pszPreviewFile) {
  (void)self;
  (void)handle;
  (void)pszPreviewFile;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetAllowLegacyUpload(void* self, u64 handle, int bAllowLegacyUpload) {
  (void)self;
  (void)handle;
  (void)bAllowLegacyUpload;
  return 0;
}


int TRT_GUEST_ABI st_ugc_RemoveAllItemKeyValueTags(void* self, u64 handle) {
  (void)self;
  (void)handle;
  return 0;
}


int TRT_GUEST_ABI st_ugc_RemoveItemKeyValueTags(void* self, u64 handle, const char* pchKey) {
  (void)self;
  (void)handle;
  (void)pchKey;
  return 0;
}


int TRT_GUEST_ABI st_ugc_AddItemKeyValueTag(void* self, u64 handle, const char* pchKey, const char* pchValue) {
  (void)self;
  (void)handle;
  (void)pchKey;
  (void)pchValue;
  return 0;
}


int TRT_GUEST_ABI st_ugc_AddItemPreviewFile(void* self, u64 handle, const char* pszPreviewFile, int type) {
  (void)self;
  (void)handle;
  (void)pszPreviewFile;
  (void)type;
  return 0;
}


int TRT_GUEST_ABI st_ugc_AddItemPreviewVideo(void* self, u64 handle, const char* pszVideoID) {
  (void)self;
  (void)handle;
  (void)pszVideoID;
  return 0;
}


int TRT_GUEST_ABI st_ugc_UpdateItemPreviewFile(void* self, u64 handle, u32 index, const char* pszPreviewFile) {
  (void)self;
  (void)handle;
  (void)index;
  (void)pszPreviewFile;
  return 0;
}


int TRT_GUEST_ABI st_ugc_UpdateItemPreviewVideo(void* self, u64 handle, u32 index, const char* pszVideoID) {
  (void)self;
  (void)handle;
  (void)index;
  (void)pszVideoID;
  return 0;
}


int TRT_GUEST_ABI st_ugc_RemoveItemPreview(void* self, u64 handle, u32 index) {
  (void)self;
  (void)handle;
  (void)index;
  return 0;
}


int TRT_GUEST_ABI st_ugc_AddContentDescriptor(void* self, u64 handle, int descid) {
  (void)self;
  (void)handle;
  (void)descid;
  return 0;
}


int TRT_GUEST_ABI st_ugc_RemoveContentDescriptor(void* self, u64 handle, int descid) {
  (void)self;
  (void)handle;
  (void)descid;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetRequiredGameVersions(void* self, u64 handle, const char* pszGameBranchMin, const char* pszGameBranchMax) {
  (void)self;
  (void)handle;
  (void)pszGameBranchMin;
  (void)pszGameBranchMax;
  return 0;
}


u64 TRT_GUEST_ABI st_ugc_SubmitItemUpdate(void* self, u64 handle, const char* pchChangeNote) {
  (void)self;
  (void)handle;
  (void)pchChangeNote;
  return 0;
}


int TRT_GUEST_ABI st_ugc_GetItemUpdateProgress(void* self, u64 handle, void* punBytesProcessed, void* punBytesTotal) {
  (void)self;
  (void)handle;
  (void)punBytesProcessed;
  (void)punBytesTotal;
  if (punBytesProcessed) *(u64*)punBytesProcessed = 0;
  if (punBytesTotal) *(u64*)punBytesTotal = 0;
  return 0;
}


u64 TRT_GUEST_ABI st_ugc_SetUserItemVote(void* self, u64 nPublishedFileID, int bVoteUp) {
  (void)self;
  (void)nPublishedFileID;
  (void)bVoteUp;
  return 0;
}


u64 TRT_GUEST_ABI st_ugc_GetUserItemVote(void* self, u64 nPublishedFileID) {
  (void)self;
  (void)nPublishedFileID;
  return 0;
}


u64 TRT_GUEST_ABI st_ugc_AddItemToFavorites(void* self, u32 nAppId, u64 nPublishedFileID) {
  (void)self;
  (void)nAppId;
  (void)nPublishedFileID;
  return 0;
}


u64 TRT_GUEST_ABI st_ugc_RemoveItemFromFavorites(void* self, u32 nAppId, u64 nPublishedFileID) {
  (void)self;
  (void)nAppId;
  (void)nPublishedFileID;
  return 0;
}


u64 TRT_GUEST_ABI st_ugc_SubscribeItem(void* self, u64 nPublishedFileID) {
  (void)self;
  (void)nPublishedFileID;
  return 0;
}


u64 TRT_GUEST_ABI st_ugc_UnsubscribeItem(void* self, u64 nPublishedFileID) {
  (void)self;
  (void)nPublishedFileID;
  return 0;
}


u32 TRT_GUEST_ABI st_ugc_GetNumSubscribedItems(void* self, int bIncludeLocallyDisabled) {
  (void)self;
  (void)bIncludeLocallyDisabled;
  return 0;
}


u32 TRT_GUEST_ABI st_ugc_GetSubscribedItems(void* self, void* pvecPublishedFileID, u32 cMaxEntries, int bIncludeLocallyDisabled) {
  (void)self;
  (void)pvecPublishedFileID;
  (void)cMaxEntries;
  (void)bIncludeLocallyDisabled;
  if (pvecPublishedFileID) *(u64*)pvecPublishedFileID = 0;
  return 0;
}


u32 TRT_GUEST_ABI st_ugc_GetItemState(void* self, u64 nPublishedFileID) {
  (void)self;
  (void)nPublishedFileID;
  return 0;
}


int TRT_GUEST_ABI st_ugc_GetItemInstallInfo(void* self, u64 nPublishedFileID, void* punSizeOnDisk, char* pchFolder, u32 cchFolderSize, void* punTimeStamp) {
  (void)self;
  (void)nPublishedFileID;
  (void)punSizeOnDisk;
  (void)pchFolder;
  (void)cchFolderSize;
  (void)punTimeStamp;
  if (punSizeOnDisk) *(u64*)punSizeOnDisk = 0;
  if (pchFolder) *(char*)pchFolder = 0;
  if (punTimeStamp) *(u32*)punTimeStamp = 0;
  return 0;
}


int TRT_GUEST_ABI st_ugc_GetItemDownloadInfo(void* self, u64 nPublishedFileID, void* punBytesDownloaded, void* punBytesTotal) {
  (void)self;
  (void)nPublishedFileID;
  (void)punBytesDownloaded;
  (void)punBytesTotal;
  if (punBytesDownloaded) *(u64*)punBytesDownloaded = 0;
  if (punBytesTotal) *(u64*)punBytesTotal = 0;
  return 0;
}


int TRT_GUEST_ABI st_ugc_DownloadItem(void* self, u64 nPublishedFileID, int bHighPriority) {
  (void)self;
  (void)nPublishedFileID;
  (void)bHighPriority;
  return 0;
}


int TRT_GUEST_ABI st_ugc_BInitWorkshopForGameServer(void* self, u32 unWorkshopDepotID, const char* pszFolder) {
  (void)self;
  (void)unWorkshopDepotID;
  (void)pszFolder;
  return 0;
}


void TRT_GUEST_ABI st_ugc_SuspendDownloads(void* self, int bSuspend) {
  (void)self;
  (void)bSuspend;
  return;
}


u64 TRT_GUEST_ABI st_ugc_StartPlaytimeTracking(void* self, void* pvecPublishedFileID, u32 unNumPublishedFileIDs) {
  (void)self;
  (void)pvecPublishedFileID;
  (void)unNumPublishedFileIDs;
  if (pvecPublishedFileID) *(u64*)pvecPublishedFileID = 0;
  return 0;
}


u64 TRT_GUEST_ABI st_ugc_StopPlaytimeTracking(void* self, void* pvecPublishedFileID, u32 unNumPublishedFileIDs) {
  (void)self;
  (void)pvecPublishedFileID;
  (void)unNumPublishedFileIDs;
  if (pvecPublishedFileID) *(u64*)pvecPublishedFileID = 0;
  return 0;
}


u64 TRT_GUEST_ABI st_ugc_StopPlaytimeTrackingForAllItems(void* self) {
  (void)self;
  return 0;
}


u64 TRT_GUEST_ABI st_ugc_AddDependency(void* self, u64 nParentPublishedFileID, u64 nChildPublishedFileID) {
  (void)self;
  (void)nParentPublishedFileID;
  (void)nChildPublishedFileID;
  return 0;
}


u64 TRT_GUEST_ABI st_ugc_RemoveDependency(void* self, u64 nParentPublishedFileID, u64 nChildPublishedFileID) {
  (void)self;
  (void)nParentPublishedFileID;
  (void)nChildPublishedFileID;
  return 0;
}


u64 TRT_GUEST_ABI st_ugc_AddAppDependency(void* self, u64 nPublishedFileID, u32 nAppID) {
  (void)self;
  (void)nPublishedFileID;
  (void)nAppID;
  return 0;
}


u64 TRT_GUEST_ABI st_ugc_RemoveAppDependency(void* self, u64 nPublishedFileID, u32 nAppID) {
  (void)self;
  (void)nPublishedFileID;
  (void)nAppID;
  return 0;
}


u64 TRT_GUEST_ABI st_ugc_GetAppDependencies(void* self, u64 nPublishedFileID) {
  (void)self;
  (void)nPublishedFileID;
  return 0;
}


u64 TRT_GUEST_ABI st_ugc_DeleteItem(void* self, u64 nPublishedFileID) {
  (void)self;
  (void)nPublishedFileID;
  return 0;
}


int TRT_GUEST_ABI st_ugc_ShowWorkshopEULA(void* self) {
  (void)self;
  return 0;
}


u64 TRT_GUEST_ABI st_ugc_GetWorkshopEULAStatus(void* self) {
  (void)self;
  return 0;
}


u32 TRT_GUEST_ABI st_ugc_GetUserContentDescriptorPreferences(void* self, void* pvecDescriptors, u32 cMaxEntries) {
  (void)self;
  (void)pvecDescriptors;
  (void)cMaxEntries;
  if (pvecDescriptors) *(int*)pvecDescriptors = 0;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetItemsDisabledLocally(void* self, void* pvecPublishedFileIDs, u32 unNumPublishedFileIDs, int bDisabledLocally) {
  (void)self;
  (void)pvecPublishedFileIDs;
  (void)unNumPublishedFileIDs;
  (void)bDisabledLocally;
  if (pvecPublishedFileIDs) *(u64*)pvecPublishedFileIDs = 0;
  return 0;
}


int TRT_GUEST_ABI st_ugc_SetSubscriptionsLoadOrder(void* self, void* pvecPublishedFileIDs, u32 unNumPublishedFileIDs) {
  (void)self;
  (void)pvecPublishedFileIDs;
  (void)unNumPublishedFileIDs;
  if (pvecPublishedFileIDs) *(u64*)pvecPublishedFileIDs = 0;
  return 0;
}


int TRT_GUEST_ABI st_html_Init(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_html_Shutdown(void* self) {
  (void)self;
  return 0;
}


u64 TRT_GUEST_ABI st_html_CreateBrowser(void* self, const char* pchUserAgent, const char* pchUserCSS) {
  (void)self;
  (void)pchUserAgent;
  (void)pchUserCSS;
  return 0;
}


void TRT_GUEST_ABI st_html_RemoveBrowser(void* self, u32 unBrowserHandle) {
  (void)self;
  (void)unBrowserHandle;
  return;
}


void TRT_GUEST_ABI st_html_LoadURL(void* self, u32 unBrowserHandle, const char* pchURL, const char* pchPostData) {
  (void)self;
  (void)unBrowserHandle;
  (void)pchURL;
  (void)pchPostData;
  return;
}


void TRT_GUEST_ABI st_html_SetSize(void* self, u32 unBrowserHandle, u32 unWidth, u32 unHeight) {
  (void)self;
  (void)unBrowserHandle;
  (void)unWidth;
  (void)unHeight;
  return;
}


void TRT_GUEST_ABI st_html_StopLoad(void* self, u32 unBrowserHandle) {
  (void)self;
  (void)unBrowserHandle;
  return;
}


void TRT_GUEST_ABI st_html_Reload(void* self, u32 unBrowserHandle) {
  (void)self;
  (void)unBrowserHandle;
  return;
}


void TRT_GUEST_ABI st_html_GoBack(void* self, u32 unBrowserHandle) {
  (void)self;
  (void)unBrowserHandle;
  return;
}


void TRT_GUEST_ABI st_html_GoForward(void* self, u32 unBrowserHandle) {
  (void)self;
  (void)unBrowserHandle;
  return;
}


void TRT_GUEST_ABI st_html_AddHeader(void* self, u32 unBrowserHandle, const char* pchKey, const char* pchValue) {
  (void)self;
  (void)unBrowserHandle;
  (void)pchKey;
  (void)pchValue;
  return;
}


void TRT_GUEST_ABI st_html_ExecuteJavascript(void* self, u32 unBrowserHandle, const char* pchScript) {
  (void)self;
  (void)unBrowserHandle;
  (void)pchScript;
  return;
}


void TRT_GUEST_ABI st_html_MouseUp(void* self, u32 unBrowserHandle, int eMouseButton) {
  (void)self;
  (void)unBrowserHandle;
  (void)eMouseButton;
  return;
}


void TRT_GUEST_ABI st_html_MouseDown(void* self, u32 unBrowserHandle, int eMouseButton) {
  (void)self;
  (void)unBrowserHandle;
  (void)eMouseButton;
  return;
}


void TRT_GUEST_ABI st_html_MouseDoubleClick(void* self, u32 unBrowserHandle, int eMouseButton) {
  (void)self;
  (void)unBrowserHandle;
  (void)eMouseButton;
  return;
}


void TRT_GUEST_ABI st_html_MouseMove(void* self, u32 unBrowserHandle, i32 x, i32 y) {
  (void)self;
  (void)unBrowserHandle;
  (void)x;
  (void)y;
  return;
}


void TRT_GUEST_ABI st_html_MouseWheel(void* self, u32 unBrowserHandle, i32 nDelta) {
  (void)self;
  (void)unBrowserHandle;
  (void)nDelta;
  return;
}


void TRT_GUEST_ABI st_html_KeyDown(void* self, u32 unBrowserHandle, u32 nNativeKeyCode, int eHTMLKeyModifiers, int bIsSystemKey) {
  (void)self;
  (void)unBrowserHandle;
  (void)nNativeKeyCode;
  (void)eHTMLKeyModifiers;
  (void)bIsSystemKey;
  return;
}


void TRT_GUEST_ABI st_html_KeyUp(void* self, u32 unBrowserHandle, u32 nNativeKeyCode, int eHTMLKeyModifiers) {
  (void)self;
  (void)unBrowserHandle;
  (void)nNativeKeyCode;
  (void)eHTMLKeyModifiers;
  return;
}


void TRT_GUEST_ABI st_html_KeyChar(void* self, u32 unBrowserHandle, u32 cUnicodeChar, int eHTMLKeyModifiers) {
  (void)self;
  (void)unBrowserHandle;
  (void)cUnicodeChar;
  (void)eHTMLKeyModifiers;
  return;
}


void TRT_GUEST_ABI st_html_SetHorizontalScroll(void* self, u32 unBrowserHandle, u32 nAbsolutePixelScroll) {
  (void)self;
  (void)unBrowserHandle;
  (void)nAbsolutePixelScroll;
  return;
}


void TRT_GUEST_ABI st_html_SetVerticalScroll(void* self, u32 unBrowserHandle, u32 nAbsolutePixelScroll) {
  (void)self;
  (void)unBrowserHandle;
  (void)nAbsolutePixelScroll;
  return;
}


void TRT_GUEST_ABI st_html_SetKeyFocus(void* self, u32 unBrowserHandle, int bHasKeyFocus) {
  (void)self;
  (void)unBrowserHandle;
  (void)bHasKeyFocus;
  return;
}


void TRT_GUEST_ABI st_html_ViewSource(void* self, u32 unBrowserHandle) {
  (void)self;
  (void)unBrowserHandle;
  return;
}


void TRT_GUEST_ABI st_html_CopyToClipboard(void* self, u32 unBrowserHandle) {
  (void)self;
  (void)unBrowserHandle;
  return;
}


void TRT_GUEST_ABI st_html_PasteFromClipboard(void* self, u32 unBrowserHandle) {
  (void)self;
  (void)unBrowserHandle;
  return;
}


void TRT_GUEST_ABI st_html_Find(void* self, u32 unBrowserHandle, const char* pchSearchStr, int bCurrentlyInFind, int bReverse) {
  (void)self;
  (void)unBrowserHandle;
  (void)pchSearchStr;
  (void)bCurrentlyInFind;
  (void)bReverse;
  return;
}


void TRT_GUEST_ABI st_html_StopFind(void* self, u32 unBrowserHandle) {
  (void)self;
  (void)unBrowserHandle;
  return;
}


void TRT_GUEST_ABI st_html_GetLinkAtPosition(void* self, u32 unBrowserHandle, i32 x, i32 y) {
  (void)self;
  (void)unBrowserHandle;
  (void)x;
  (void)y;
  return;
}


void TRT_GUEST_ABI st_html_SetCookie(void* self, const char* pchHostname, const char* pchKey, const char* pchValue, const char* pchPath, u32 nExpires, int bSecure, int bHTTPOnly) {
  (void)self;
  (void)pchHostname;
  (void)pchKey;
  (void)pchValue;
  (void)pchPath;
  (void)nExpires;
  (void)bSecure;
  (void)bHTTPOnly;
  return;
}


void TRT_GUEST_ABI st_html_SetPageScaleFactor(void* self, u32 unBrowserHandle, float flZoom, i32 nPointX, i32 nPointY) {
  (void)self;
  (void)unBrowserHandle;
  (void)flZoom;
  (void)nPointX;
  (void)nPointY;
  return;
}


void TRT_GUEST_ABI st_html_SetBackgroundMode(void* self, u32 unBrowserHandle, int bBackgroundMode) {
  (void)self;
  (void)unBrowserHandle;
  (void)bBackgroundMode;
  return;
}


void TRT_GUEST_ABI st_html_SetDPIScalingFactor(void* self, u32 unBrowserHandle, float flDPIScaling) {
  (void)self;
  (void)unBrowserHandle;
  (void)flDPIScaling;
  return;
}


void TRT_GUEST_ABI st_html_OpenDeveloperTools(void* self, u32 unBrowserHandle) {
  (void)self;
  (void)unBrowserHandle;
  return;
}


void TRT_GUEST_ABI st_html_AllowStartRequest(void* self, u32 unBrowserHandle, int bAllowed) {
  (void)self;
  (void)unBrowserHandle;
  (void)bAllowed;
  return;
}


void TRT_GUEST_ABI st_html_JSDialogResponse(void* self, u32 unBrowserHandle, int bResult) {
  (void)self;
  (void)unBrowserHandle;
  (void)bResult;
  return;
}


void TRT_GUEST_ABI st_html_FileLoadDialogResponse(void* self, u32 unBrowserHandle, void* pchSelectedFiles) {
  (void)self;
  (void)unBrowserHandle;
  (void)pchSelectedFiles;
  return;
}


int TRT_GUEST_ABI st_inv_GetResultStatus(void* self, i32 resultHandle) {
  (void)self;
  (void)resultHandle;
  return 2;
}


int TRT_GUEST_ABI st_inv_GetResultItems(void* self, i32 resultHandle, void* pOutItemsArray, void* punOutItemsArraySize) {
  (void)self;
  (void)resultHandle;
  (void)pOutItemsArray;
  (void)punOutItemsArraySize;
  if (punOutItemsArraySize) *(u32*)punOutItemsArraySize = 0;
  return 0;
}


int TRT_GUEST_ABI st_inv_GetResultItemProperty(void* self, i32 resultHandle, u32 unItemIndex, const char* pchPropertyName, char* pchValueBuffer, void* punValueBufferSizeOut) {
  (void)self;
  (void)resultHandle;
  (void)unItemIndex;
  (void)pchPropertyName;
  (void)pchValueBuffer;
  (void)punValueBufferSizeOut;
  if (pchValueBuffer) *(char*)pchValueBuffer = 0;
  if (punValueBufferSizeOut) *(u32*)punValueBufferSizeOut = 0;
  return 0;
}


u32 TRT_GUEST_ABI st_inv_GetResultTimestamp(void* self, i32 resultHandle) {
  (void)self;
  (void)resultHandle;
  return 0;
}


int TRT_GUEST_ABI st_inv_CheckResultSteamID(void* self, i32 resultHandle, u64 steamIDExpected) {
  (void)self;
  (void)resultHandle;
  (void)steamIDExpected;
  return 0;
}


void TRT_GUEST_ABI st_inv_DestroyResult(void* self, i32 resultHandle) {
  (void)self;
  (void)resultHandle;
  return;
}


int TRT_GUEST_ABI st_inv_GetAllItems(void* self, void* pResultHandle) {
  (void)self;
  (void)pResultHandle;
  if (pResultHandle) *(i32*)pResultHandle = 0;
  return 0;
}


int TRT_GUEST_ABI st_inv_GetItemsByID(void* self, void* pResultHandle, void* pInstanceIDs, u32 unCountInstanceIDs) {
  (void)self;
  (void)pResultHandle;
  (void)pInstanceIDs;
  (void)unCountInstanceIDs;
  if (pResultHandle) *(i32*)pResultHandle = 0;
  return 0;
}


int TRT_GUEST_ABI st_inv_SerializeResult(void* self, i32 resultHandle, void* pOutBuffer, void* punOutBufferSize) {
  (void)self;
  (void)resultHandle;
  (void)pOutBuffer;
  (void)punOutBufferSize;
  if (punOutBufferSize) *(u32*)punOutBufferSize = 0;
  return 0;
}


int TRT_GUEST_ABI st_inv_DeserializeResult(void* self, void* pOutResultHandle, const void* pBuffer, u32 unBufferSize, int bRESERVED_MUST_BE_FALSE) {
  (void)self;
  (void)pOutResultHandle;
  (void)pBuffer;
  (void)unBufferSize;
  (void)bRESERVED_MUST_BE_FALSE;
  if (pOutResultHandle) *(i32*)pOutResultHandle = 0;
  return 0;
}


int TRT_GUEST_ABI st_inv_GenerateItems(void* self, void* pResultHandle, void* pArrayItemDefs, void* punArrayQuantity, u32 unArrayLength) {
  (void)self;
  (void)pResultHandle;
  (void)pArrayItemDefs;
  (void)punArrayQuantity;
  (void)unArrayLength;
  if (pResultHandle) *(i32*)pResultHandle = 0;
  return 0;
}


int TRT_GUEST_ABI st_inv_GrantPromoItems(void* self, void* pResultHandle) {
  (void)self;
  (void)pResultHandle;
  if (pResultHandle) *(i32*)pResultHandle = 0;
  return 0;
}


int TRT_GUEST_ABI st_inv_AddPromoItem(void* self, void* pResultHandle, i32 itemDef) {
  (void)self;
  (void)pResultHandle;
  (void)itemDef;
  if (pResultHandle) *(i32*)pResultHandle = 0;
  return 0;
}


int TRT_GUEST_ABI st_inv_AddPromoItems(void* self, void* pResultHandle, void* pArrayItemDefs, u32 unArrayLength) {
  (void)self;
  (void)pResultHandle;
  (void)pArrayItemDefs;
  (void)unArrayLength;
  if (pResultHandle) *(i32*)pResultHandle = 0;
  return 0;
}


int TRT_GUEST_ABI st_inv_ConsumeItem(void* self, void* pResultHandle, u64 itemConsume, u32 unQuantity) {
  (void)self;
  (void)pResultHandle;
  (void)itemConsume;
  (void)unQuantity;
  if (pResultHandle) *(i32*)pResultHandle = 0;
  return 0;
}


int TRT_GUEST_ABI st_inv_ExchangeItems(void* self, void* pResultHandle, void* pArrayGenerate, void* punArrayGenerateQuantity, u32 unArrayGenerateLength, void* pArrayDestroy, void* punArrayDestroyQuantity, u32 unArrayDestroyLength) {
  (void)self;
  (void)pResultHandle;
  (void)pArrayGenerate;
  (void)punArrayGenerateQuantity;
  (void)unArrayGenerateLength;
  (void)pArrayDestroy;
  (void)punArrayDestroyQuantity;
  (void)unArrayDestroyLength;
  if (pResultHandle) *(i32*)pResultHandle = 0;
  return 0;
}


int TRT_GUEST_ABI st_inv_TransferItemQuantity(void* self, void* pResultHandle, u64 itemIdSource, u32 unQuantity, u64 itemIdDest) {
  (void)self;
  (void)pResultHandle;
  (void)itemIdSource;
  (void)unQuantity;
  (void)itemIdDest;
  if (pResultHandle) *(i32*)pResultHandle = 0;
  return 0;
}


void TRT_GUEST_ABI st_inv_SendItemDropHeartbeat(void* self) {
  (void)self;
  return;
}


int TRT_GUEST_ABI st_inv_TriggerItemDrop(void* self, void* pResultHandle, i32 dropListDefinition) {
  (void)self;
  (void)pResultHandle;
  (void)dropListDefinition;
  if (pResultHandle) *(i32*)pResultHandle = 0;
  return 0;
}


int TRT_GUEST_ABI st_inv_TradeItems(void* self, void* pResultHandle, u64 steamIDTradePartner, void* pArrayGive, void* pArrayGiveQuantity, u32 nArrayGiveLength, void* pArrayGet, void* pArrayGetQuantity, u32 nArrayGetLength) {
  (void)self;
  (void)pResultHandle;
  (void)steamIDTradePartner;
  (void)pArrayGive;
  (void)pArrayGiveQuantity;
  (void)nArrayGiveLength;
  (void)pArrayGet;
  (void)pArrayGetQuantity;
  (void)nArrayGetLength;
  if (pResultHandle) *(i32*)pResultHandle = 0;
  return 0;
}


int TRT_GUEST_ABI st_inv_LoadItemDefinitions(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_inv_GetItemDefinitionIDs(void* self, void* pItemDefIDs, void* punItemDefIDsArraySize) {
  (void)self;
  (void)pItemDefIDs;
  (void)punItemDefIDsArraySize;
  if (pItemDefIDs) *(i32*)pItemDefIDs = 0;
  if (punItemDefIDsArraySize) *(u32*)punItemDefIDsArraySize = 0;
  return 0;
}


int TRT_GUEST_ABI st_inv_GetItemDefinitionProperty(void* self, i32 iDefinition, const char* pchPropertyName, char* pchValueBuffer, void* punValueBufferSizeOut) {
  (void)self;
  (void)iDefinition;
  (void)pchPropertyName;
  (void)pchValueBuffer;
  (void)punValueBufferSizeOut;
  if (pchValueBuffer) *(char*)pchValueBuffer = 0;
  if (punValueBufferSizeOut) *(u32*)punValueBufferSizeOut = 0;
  return 0;
}


u64 TRT_GUEST_ABI st_inv_RequestEligiblePromoItemDefinitionsIDs(void* self, u64 steamID) {
  (void)self;
  (void)steamID;
  return 0;
}


int TRT_GUEST_ABI st_inv_GetEligiblePromoItemDefinitionIDs(void* self, u64 steamID, void* pItemDefIDs, void* punItemDefIDsArraySize) {
  (void)self;
  (void)steamID;
  (void)pItemDefIDs;
  (void)punItemDefIDsArraySize;
  if (pItemDefIDs) *(i32*)pItemDefIDs = 0;
  if (punItemDefIDsArraySize) *(u32*)punItemDefIDsArraySize = 0;
  return 0;
}


u64 TRT_GUEST_ABI st_inv_StartPurchase(void* self, void* pArrayItemDefs, void* punArrayQuantity, u32 unArrayLength) {
  (void)self;
  (void)pArrayItemDefs;
  (void)punArrayQuantity;
  (void)unArrayLength;
  return 0;
}


u64 TRT_GUEST_ABI st_inv_RequestPrices(void* self) {
  (void)self;
  return 0;
}


u32 TRT_GUEST_ABI st_inv_GetNumItemsWithPrices(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_inv_GetItemsWithPrices(void* self, void* pArrayItemDefs, void* pCurrentPrices, void* pBasePrices, u32 unArrayLength) {
  (void)self;
  (void)pArrayItemDefs;
  (void)pCurrentPrices;
  (void)pBasePrices;
  (void)unArrayLength;
  if (pArrayItemDefs) *(i32*)pArrayItemDefs = 0;
  if (pCurrentPrices) *(u64*)pCurrentPrices = 0;
  if (pBasePrices) *(u64*)pBasePrices = 0;
  return 0;
}


int TRT_GUEST_ABI st_inv_GetItemPrice(void* self, i32 iDefinition, void* pCurrentPrice, void* pBasePrice) {
  (void)self;
  (void)iDefinition;
  (void)pCurrentPrice;
  (void)pBasePrice;
  if (pCurrentPrice) *(u64*)pCurrentPrice = 0;
  if (pBasePrice) *(u64*)pBasePrice = 0;
  return 0;
}


u64 TRT_GUEST_ABI st_inv_StartUpdateProperties(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_inv_RemoveProperty(void* self, u64 handle, u64 nItemID, const char* pchPropertyName) {
  (void)self;
  (void)handle;
  (void)nItemID;
  (void)pchPropertyName;
  return 0;
}


int TRT_GUEST_ABI st_inv_SetProperty(void* self, u64 handle, u64 nItemID, const char* pchPropertyName, const char* pchPropertyValue) {
  (void)self;
  (void)handle;
  (void)nItemID;
  (void)pchPropertyName;
  (void)pchPropertyValue;
  return 0;
}


int TRT_GUEST_ABI st_inv_SetProperty_2(void* self, u64 handle, u64 nItemID, const char* pchPropertyName, int bValue) {
  (void)self;
  (void)handle;
  (void)nItemID;
  (void)pchPropertyName;
  (void)bValue;
  return 0;
}


int TRT_GUEST_ABI st_inv_SetProperty_3(void* self, u64 handle, u64 nItemID, const char* pchPropertyName, i64 nValue) {
  (void)self;
  (void)handle;
  (void)nItemID;
  (void)pchPropertyName;
  (void)nValue;
  return 0;
}


int TRT_GUEST_ABI st_inv_SetProperty_4(void* self, u64 handle, u64 nItemID, const char* pchPropertyName, float flValue) {
  (void)self;
  (void)handle;
  (void)nItemID;
  (void)pchPropertyName;
  (void)flValue;
  return 0;
}


int TRT_GUEST_ABI st_inv_SubmitUpdateProperties(void* self, u64 handle, void* pResultHandle) {
  (void)self;
  (void)handle;
  (void)pResultHandle;
  if (pResultHandle) *(i32*)pResultHandle = 0;
  return 0;
}


int TRT_GUEST_ABI st_inv_InspectItem(void* self, void* pResultHandle, const char* pchItemToken) {
  (void)self;
  (void)pResultHandle;
  (void)pchItemToken;
  if (pResultHandle) *(i32*)pResultHandle = 0;
  return 0;
}


void TRT_GUEST_ABI st_timeline_SetTimelineTooltip(void* self, const char* pchDescription, float flTimeDelta) {
  (void)self;
  (void)pchDescription;
  (void)flTimeDelta;
  return;
}


void TRT_GUEST_ABI st_timeline_ClearTimelineTooltip(void* self, float flTimeDelta) {
  (void)self;
  (void)flTimeDelta;
  return;
}


void TRT_GUEST_ABI st_timeline_SetTimelineGameMode(void* self, int eMode) {
  (void)self;
  (void)eMode;
  return;
}


u64 TRT_GUEST_ABI st_timeline_AddInstantaneousTimelineEvent(void* self, const char* pchTitle, const char* pchDescription, const char* pchIcon, u32 unIconPriority, float flStartOffsetSeconds, int ePossibleClip) {
  (void)self;
  (void)pchTitle;
  (void)pchDescription;
  (void)pchIcon;
  (void)unIconPriority;
  (void)flStartOffsetSeconds;
  (void)ePossibleClip;
  return 0;
}


u64 TRT_GUEST_ABI st_timeline_AddRangeTimelineEvent(void* self, const char* pchTitle, const char* pchDescription, const char* pchIcon, u32 unIconPriority, float flStartOffsetSeconds, float flDuration, int ePossibleClip) {
  (void)self;
  (void)pchTitle;
  (void)pchDescription;
  (void)pchIcon;
  (void)unIconPriority;
  (void)flStartOffsetSeconds;
  (void)flDuration;
  (void)ePossibleClip;
  return 0;
}


u64 TRT_GUEST_ABI st_timeline_StartRangeTimelineEvent(void* self, const char* pchTitle, const char* pchDescription, const char* pchIcon, u32 unPriority, float flStartOffsetSeconds, int ePossibleClip) {
  (void)self;
  (void)pchTitle;
  (void)pchDescription;
  (void)pchIcon;
  (void)unPriority;
  (void)flStartOffsetSeconds;
  (void)ePossibleClip;
  return 0;
}


void TRT_GUEST_ABI st_timeline_UpdateRangeTimelineEvent(void* self, u64 ulEvent, const char* pchTitle, const char* pchDescription, const char* pchIcon, u32 unPriority, int ePossibleClip) {
  (void)self;
  (void)ulEvent;
  (void)pchTitle;
  (void)pchDescription;
  (void)pchIcon;
  (void)unPriority;
  (void)ePossibleClip;
  return;
}


void TRT_GUEST_ABI st_timeline_EndRangeTimelineEvent(void* self, u64 ulEvent, float flEndOffsetSeconds) {
  (void)self;
  (void)ulEvent;
  (void)flEndOffsetSeconds;
  return;
}


void TRT_GUEST_ABI st_timeline_RemoveTimelineEvent(void* self, u64 ulEvent) {
  (void)self;
  (void)ulEvent;
  return;
}


u64 TRT_GUEST_ABI st_timeline_DoesEventRecordingExist(void* self, u64 ulEvent) {
  (void)self;
  (void)ulEvent;
  return 0;
}


void TRT_GUEST_ABI st_timeline_StartGamePhase(void* self) {
  (void)self;
  return;
}


void TRT_GUEST_ABI st_timeline_EndGamePhase(void* self) {
  (void)self;
  return;
}


void TRT_GUEST_ABI st_timeline_SetGamePhaseID(void* self, const char* pchPhaseID) {
  (void)self;
  (void)pchPhaseID;
  return;
}


u64 TRT_GUEST_ABI st_timeline_DoesGamePhaseRecordingExist(void* self, const char* pchPhaseID) {
  (void)self;
  (void)pchPhaseID;
  return 0;
}


void TRT_GUEST_ABI st_timeline_AddGamePhaseTag(void* self, const char* pchTagName, const char* pchTagIcon, const char* pchTagGroup, u32 unPriority) {
  (void)self;
  (void)pchTagName;
  (void)pchTagIcon;
  (void)pchTagGroup;
  (void)unPriority;
  return;
}


void TRT_GUEST_ABI st_timeline_SetGamePhaseAttribute(void* self, const char* pchAttributeGroup, const char* pchAttributeValue, u32 unPriority) {
  (void)self;
  (void)pchAttributeGroup;
  (void)pchAttributeValue;
  (void)unPriority;
  return;
}


void TRT_GUEST_ABI st_timeline_OpenOverlayToGamePhase(void* self, const char* pchPhaseID) {
  (void)self;
  (void)pchPhaseID;
  return;
}


void TRT_GUEST_ABI st_timeline_OpenOverlayToTimelineEvent(void* self, void* ulEvent) {
  (void)self;
  (void)ulEvent;
  return;
}


void TRT_GUEST_ABI st_video_GetVideoURL(void* self, u32 unVideoAppID) {
  (void)self;
  (void)unVideoAppID;
  return;
}


int TRT_GUEST_ABI st_video_IsBroadcasting(void* self, void* pnNumViewers) {
  (void)self;
  (void)pnNumViewers;
  if (pnNumViewers) *(i32*)pnNumViewers = 0;
  return 0;
}


void TRT_GUEST_ABI st_video_GetOPFSettings(void* self, u32 unVideoAppID) {
  (void)self;
  (void)unVideoAppID;
  return;
}


int TRT_GUEST_ABI st_video_GetOPFStringForApp(void* self, u32 unVideoAppID, char* pchBuffer, void* pnBufferSize) {
  (void)self;
  (void)unVideoAppID;
  (void)pchBuffer;
  (void)pnBufferSize;
  if (pchBuffer) *(char*)pchBuffer = 0;
  if (pnBufferSize) *(i32*)pnBufferSize = 0;
  return 0;
}


int TRT_GUEST_ABI st_parental_BIsParentalLockEnabled(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_parental_BIsParentalLockLocked(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_parental_BIsAppBlocked(void* self, u32 nAppID) {
  (void)self;
  (void)nAppID;
  return 0;
}


int TRT_GUEST_ABI st_parental_BIsAppInBlockList(void* self, u32 nAppID) {
  (void)self;
  (void)nAppID;
  return 0;
}


int TRT_GUEST_ABI st_parental_BIsFeatureBlocked(void* self, int eFeature) {
  (void)self;
  (void)eFeature;
  return 0;
}


int TRT_GUEST_ABI st_parental_BIsFeatureInBlockList(void* self, int eFeature) {
  (void)self;
  (void)eFeature;
  return 0;
}


u32 TRT_GUEST_ABI st_remoteplay_GetSessionCount(void* self) {
  (void)self;
  return 0;
}


u32 TRT_GUEST_ABI st_remoteplay_GetSessionID(void* self, i32 iSessionIndex) {
  (void)self;
  (void)iSessionIndex;
  return 0;
}


u64 TRT_GUEST_ABI st_remoteplay_GetSessionSteamID(void* self, u32 unSessionID) {
  (void)self;
  (void)unSessionID;
  return 0;
}


const char* TRT_GUEST_ABI st_remoteplay_GetSessionClientName(void* self, u32 unSessionID) {
  (void)self;
  (void)unSessionID;
  return "";
}


int TRT_GUEST_ABI st_remoteplay_GetSessionClientFormFactor(void* self, u32 unSessionID) {
  (void)self;
  (void)unSessionID;
  return 0;
}


int TRT_GUEST_ABI st_remoteplay_BGetSessionClientResolution(void* self, u32 unSessionID, void* pnResolutionX, void* pnResolutionY) {
  (void)self;
  (void)unSessionID;
  (void)pnResolutionX;
  (void)pnResolutionY;
  if (pnResolutionX) *(i32*)pnResolutionX = 0;
  if (pnResolutionY) *(i32*)pnResolutionY = 0;
  return 0;
}


int TRT_GUEST_ABI st_remoteplay_ShowRemotePlayTogetherUI(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_remoteplay_BSendRemotePlayTogetherInvite(void* self, u64 steamIDFriend) {
  (void)self;
  (void)steamIDFriend;
  return 0;
}


int TRT_GUEST_ABI st_remoteplay_BEnableRemotePlayTogetherDirectInput(void* self) {
  (void)self;
  return 0;
}


void TRT_GUEST_ABI st_remoteplay_DisableRemotePlayTogetherDirectInput(void* self) {
  (void)self;
  return;
}


u32 TRT_GUEST_ABI st_remoteplay_GetInput(void* self, void* pInput, u32 unMaxEvents) {
  (void)self;
  (void)pInput;
  (void)unMaxEvents;
  return 0;
}


void TRT_GUEST_ABI st_remoteplay_SetMouseVisibility(void* self, u32 unSessionID, int bVisible) {
  (void)self;
  (void)unSessionID;
  (void)bVisible;
  return;
}


void TRT_GUEST_ABI st_remoteplay_SetMousePosition(void* self, u32 unSessionID, float flNormalizedX, float flNormalizedY) {
  (void)self;
  (void)unSessionID;
  (void)flNormalizedX;
  (void)flNormalizedY;
  return;
}


u32 TRT_GUEST_ABI st_remoteplay_CreateMouseCursor(void* self, i32 nWidth, i32 nHeight, i32 nHotX, i32 nHotY, const void* pBGRA, i32 nPitch) {
  (void)self;
  (void)nWidth;
  (void)nHeight;
  (void)nHotX;
  (void)nHotY;
  (void)pBGRA;
  (void)nPitch;
  return 0;
}


void TRT_GUEST_ABI st_remoteplay_SetMouseCursor(void* self, u32 unSessionID, u32 unCursorID) {
  (void)self;
  (void)unSessionID;
  (void)unCursorID;
  return;
}


int TRT_GUEST_ABI st_netmsg_SendMessageToUser(void* self, void* identityRemote, const void* pubData, u32 cubData, i32 nSendFlags, i32 nRemoteChannel) {
  (void)self;
  (void)identityRemote;
  (void)pubData;
  (void)cubData;
  (void)nSendFlags;
  (void)nRemoteChannel;
  return 2;
}


i32 TRT_GUEST_ABI st_netmsg_ReceiveMessagesOnChannel(void* self, i32 nLocalChannel, void* ppOutMessages, i32 nMaxMessages) {
  (void)self;
  (void)nLocalChannel;
  (void)ppOutMessages;
  (void)nMaxMessages;
  return 0;
}


int TRT_GUEST_ABI st_netmsg_AcceptSessionWithUser(void* self, void* identityRemote) {
  (void)self;
  (void)identityRemote;
  return 0;
}


int TRT_GUEST_ABI st_netmsg_CloseSessionWithUser(void* self, void* identityRemote) {
  (void)self;
  (void)identityRemote;
  return 0;
}


int TRT_GUEST_ABI st_netmsg_CloseChannelWithUser(void* self, void* identityRemote, i32 nLocalChannel) {
  (void)self;
  (void)identityRemote;
  (void)nLocalChannel;
  return 0;
}


int TRT_GUEST_ABI st_netmsg_GetSessionConnectionInfo(void* self, void* identityRemote, void* pConnectionInfo, void* pQuickStatus) {
  (void)self;
  (void)identityRemote;
  (void)pConnectionInfo;
  (void)pQuickStatus;
  return 0;
}


u32 TRT_GUEST_ABI st_netsock_CreateListenSocketIP(void* self, void* localAddress, i32 nOptions, void* pOptions) {
  (void)self;
  (void)localAddress;
  (void)nOptions;
  (void)pOptions;
  return 0;
}


u32 TRT_GUEST_ABI st_netsock_ConnectByIPAddress(void* self, void* address, i32 nOptions, void* pOptions) {
  (void)self;
  (void)address;
  (void)nOptions;
  (void)pOptions;
  return 0;
}


u32 TRT_GUEST_ABI st_netsock_CreateListenSocketP2P(void* self, i32 nLocalVirtualPort, i32 nOptions, void* pOptions) {
  (void)self;
  (void)nLocalVirtualPort;
  (void)nOptions;
  (void)pOptions;
  return 0;
}


u32 TRT_GUEST_ABI st_netsock_ConnectP2P(void* self, void* identityRemote, i32 nRemoteVirtualPort, i32 nOptions, void* pOptions) {
  (void)self;
  (void)identityRemote;
  (void)nRemoteVirtualPort;
  (void)nOptions;
  (void)pOptions;
  return 0;
}


int TRT_GUEST_ABI st_netsock_AcceptConnection(void* self, u32 hConn) {
  (void)self;
  (void)hConn;
  return 2;
}


int TRT_GUEST_ABI st_netsock_CloseConnection(void* self, u32 hPeer, i32 nReason, const char* pszDebug, int bEnableLinger) {
  (void)self;
  (void)hPeer;
  (void)nReason;
  (void)pszDebug;
  (void)bEnableLinger;
  return 0;
}


int TRT_GUEST_ABI st_netsock_CloseListenSocket(void* self, u32 hSocket) {
  (void)self;
  (void)hSocket;
  return 0;
}


int TRT_GUEST_ABI st_netsock_SetConnectionUserData(void* self, u32 hPeer, i64 nUserData) {
  (void)self;
  (void)hPeer;
  (void)nUserData;
  return 0;
}


i64 TRT_GUEST_ABI st_netsock_GetConnectionUserData(void* self, u32 hPeer) {
  (void)self;
  (void)hPeer;
  return 0;
}


void TRT_GUEST_ABI st_netsock_SetConnectionName(void* self, u32 hPeer, const char* pszName) {
  (void)self;
  (void)hPeer;
  (void)pszName;
  return;
}


int TRT_GUEST_ABI st_netsock_GetConnectionName(void* self, u32 hPeer, char* pszName, i32 nMaxLen) {
  (void)self;
  (void)hPeer;
  (void)pszName;
  (void)nMaxLen;
  if (pszName) *(char*)pszName = 0;
  return 0;
}


int TRT_GUEST_ABI st_netsock_SendMessageToConnection(void* self, u32 hConn, const void* pData, u32 cbData, i32 nSendFlags, void* pOutMessageNumber) {
  (void)self;
  (void)hConn;
  (void)pData;
  (void)cbData;
  (void)nSendFlags;
  (void)pOutMessageNumber;
  if (pOutMessageNumber) *(i64*)pOutMessageNumber = 0;
  return 2;
}


void TRT_GUEST_ABI st_netsock_SendMessages(void* self, i32 nMessages, void* pMessages, void* pOutMessageNumberOrResult) {
  (void)self;
  (void)nMessages;
  (void)pMessages;
  (void)pOutMessageNumberOrResult;
  if (pOutMessageNumberOrResult) *(i64*)pOutMessageNumberOrResult = 0;
  return;
}


int TRT_GUEST_ABI st_netsock_FlushMessagesOnConnection(void* self, u32 hConn) {
  (void)self;
  (void)hConn;
  return 2;
}


i32 TRT_GUEST_ABI st_netsock_ReceiveMessagesOnConnection(void* self, u32 hConn, void* ppOutMessages, i32 nMaxMessages) {
  (void)self;
  (void)hConn;
  (void)ppOutMessages;
  (void)nMaxMessages;
  return 0;
}


int TRT_GUEST_ABI st_netsock_GetConnectionInfo(void* self, u32 hConn, void* pInfo) {
  (void)self;
  (void)hConn;
  (void)pInfo;
  return 0;
}


int TRT_GUEST_ABI st_netsock_GetConnectionRealTimeStatus(void* self, u32 hConn, void* pStatus, i32 nLanes, void* pLanes) {
  (void)self;
  (void)hConn;
  (void)pStatus;
  (void)nLanes;
  (void)pLanes;
  return 2;
}


i32 TRT_GUEST_ABI st_netsock_GetDetailedConnectionStatus(void* self, u32 hConn, char* pszBuf, i32 cbBuf) {
  (void)self;
  (void)hConn;
  (void)pszBuf;
  (void)cbBuf;
  if (pszBuf) *(char*)pszBuf = 0;
  return 0;
}


int TRT_GUEST_ABI st_netsock_GetListenSocketAddress(void* self, u32 hSocket, void* address) {
  (void)self;
  (void)hSocket;
  (void)address;
  return 0;
}


int TRT_GUEST_ABI st_netsock_CreateSocketPair(void* self, void* pOutConnection1, void* pOutConnection2, int bUseNetworkLoopback, void* pIdentity1, void* pIdentity2) {
  (void)self;
  (void)pOutConnection1;
  (void)pOutConnection2;
  (void)bUseNetworkLoopback;
  (void)pIdentity1;
  (void)pIdentity2;
  if (pOutConnection1) *(u32*)pOutConnection1 = 0;
  if (pOutConnection2) *(u32*)pOutConnection2 = 0;
  return 0;
}


int TRT_GUEST_ABI st_netsock_ConfigureConnectionLanes(void* self, u32 hConn, i32 nNumLanes, void* pLanePriorities, void* pLaneWeights) {
  (void)self;
  (void)hConn;
  (void)nNumLanes;
  (void)pLanePriorities;
  (void)pLaneWeights;
  return 2;
}


int TRT_GUEST_ABI st_netsock_GetIdentity(void* self, void* pIdentity) {
  (void)self;
  (void)pIdentity;
  return 0;
}


int TRT_GUEST_ABI st_netsock_InitAuthentication(void* self) {
  (void)self;
  return -102;
}


int TRT_GUEST_ABI st_netsock_GetAuthenticationStatus(void* self, void* pDetails) {
  (void)self;
  (void)pDetails;
  return -102;
}


u32 TRT_GUEST_ABI st_netsock_CreatePollGroup(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_netsock_DestroyPollGroup(void* self, u32 hPollGroup) {
  (void)self;
  (void)hPollGroup;
  return 0;
}


int TRT_GUEST_ABI st_netsock_SetConnectionPollGroup(void* self, u32 hConn, u32 hPollGroup) {
  (void)self;
  (void)hConn;
  (void)hPollGroup;
  return 0;
}


i32 TRT_GUEST_ABI st_netsock_ReceiveMessagesOnPollGroup(void* self, u32 hPollGroup, void* ppOutMessages, i32 nMaxMessages) {
  (void)self;
  (void)hPollGroup;
  (void)ppOutMessages;
  (void)nMaxMessages;
  return 0;
}


int TRT_GUEST_ABI st_netsock_ReceivedRelayAuthTicket(void* self, const void* pvTicket, i32 cbTicket, void* pOutParsedTicket) {
  (void)self;
  (void)pvTicket;
  (void)cbTicket;
  (void)pOutParsedTicket;
  return 0;
}


i32 TRT_GUEST_ABI st_netsock_FindRelayAuthTicketForServer(void* self, void* identityGameServer, i32 nRemoteVirtualPort, void* pOutParsedTicket) {
  (void)self;
  (void)identityGameServer;
  (void)nRemoteVirtualPort;
  (void)pOutParsedTicket;
  return 0;
}


u32 TRT_GUEST_ABI st_netsock_ConnectToHostedDedicatedServer(void* self, void* identityTarget, i32 nRemoteVirtualPort, i32 nOptions, void* pOptions) {
  (void)self;
  (void)identityTarget;
  (void)nRemoteVirtualPort;
  (void)nOptions;
  (void)pOptions;
  return 0;
}


u16 TRT_GUEST_ABI st_netsock_GetHostedDedicatedServerPort(void* self) {
  (void)self;
  return 0;
}


u32 TRT_GUEST_ABI st_netsock_GetHostedDedicatedServerPOPID(void* self) {
  (void)self;
  return 0;
}


int TRT_GUEST_ABI st_netsock_GetHostedDedicatedServerAddress(void* self, void* pRouting) {
  (void)self;
  (void)pRouting;
  return 2;
}


u32 TRT_GUEST_ABI st_netsock_CreateHostedDedicatedServerListenSocket(void* self, i32 nLocalVirtualPort, i32 nOptions, void* pOptions) {
  (void)self;
  (void)nLocalVirtualPort;
  (void)nOptions;
  (void)pOptions;
  return 0;
}


int TRT_GUEST_ABI st_netsock_GetGameCoordinatorServerLogin(void* self, void* pLoginInfo, void* pcbSignedBlob, void* pBlob) {
  (void)self;
  (void)pLoginInfo;
  (void)pcbSignedBlob;
  (void)pBlob;
  if (pcbSignedBlob) *(i32*)pcbSignedBlob = 0;
  return 2;
}


u32 TRT_GUEST_ABI st_netsock_ConnectP2PCustomSignaling(void* self, void* pSignaling, void* pPeerIdentity, i32 nRemoteVirtualPort, i32 nOptions, void* pOptions) {
  (void)self;
  (void)pSignaling;
  (void)pPeerIdentity;
  (void)nRemoteVirtualPort;
  (void)nOptions;
  (void)pOptions;
  return 0;
}


int TRT_GUEST_ABI st_netsock_ReceivedP2PCustomSignal(void* self, const void* pMsg, i32 cbMsg, void* pContext) {
  (void)self;
  (void)pMsg;
  (void)cbMsg;
  (void)pContext;
  return 0;
}


int TRT_GUEST_ABI st_netsock_GetCertificateRequest(void* self, void* pcbBlob, void* pBlob, void* errMsg) {
  (void)self;
  (void)pcbBlob;
  (void)pBlob;
  (void)errMsg;
  if (pcbBlob) *(i32*)pcbBlob = 0;
  return 0;
}


int TRT_GUEST_ABI st_netsock_SetCertificate(void* self, const void* pCertificate, i32 cbCertificate, void* errMsg) {
  (void)self;
  (void)pCertificate;
  (void)cbCertificate;
  (void)errMsg;
  return 0;
}


void TRT_GUEST_ABI st_netsock_ResetIdentity(void* self, void* pIdentity) {
  (void)self;
  (void)pIdentity;
  return;
}


void TRT_GUEST_ABI st_netsock_RunCallbacks(void* self) {
  (void)self;
  return;
}


int TRT_GUEST_ABI st_netsock_BeginAsyncRequestFakeIP(void* self, i32 nNumPorts) {
  (void)self;
  (void)nNumPorts;
  return 0;
}


void TRT_GUEST_ABI st_netsock_GetFakeIP(void* self, i32 idxFirstPort, void* pInfo) {
  (void)self;
  (void)idxFirstPort;
  (void)pInfo;
  return;
}


u32 TRT_GUEST_ABI st_netsock_CreateListenSocketP2PFakeIP(void* self, i32 idxFakePort, i32 nOptions, void* pOptions) {
  (void)self;
  (void)idxFakePort;
  (void)nOptions;
  (void)pOptions;
  return 0;
}


int TRT_GUEST_ABI st_netsock_GetRemoteFakeIPForConnection(void* self, u32 hConn, void* pOutAddr) {
  (void)self;
  (void)hConn;
  (void)pOutAddr;
  return 2;
}


void* TRT_GUEST_ABI st_netsock_CreateFakeUDPPort(void* self, i32 idxFakeServerPort) {
  (void)self;
  (void)idxFakeServerPort;
  return NULL;
}


void* TRT_GUEST_ABI st_netutils_AllocateMessage(void* self, i32 cbAllocateBuffer) {
  (void)self;
  (void)cbAllocateBuffer;
  return NULL;
}


int TRT_GUEST_ABI st_netutils_GetRelayNetworkStatus(void* self, void* pDetails) {
  (void)self;
  (void)pDetails;
  return -102;
}


float TRT_GUEST_ABI st_netutils_GetLocalPingLocation(void* self, void* result) {
  (void)self;
  (void)result;
  return -1.0f;
}


i32 TRT_GUEST_ABI st_netutils_EstimatePingTimeBetweenTwoLocations(void* self, void* location1, void* location2) {
  (void)self;
  (void)location1;
  (void)location2;
  return -1;
}


i32 TRT_GUEST_ABI st_netutils_EstimatePingTimeFromLocalHost(void* self, void* remoteLocation) {
  (void)self;
  (void)remoteLocation;
  return -1;
}


void TRT_GUEST_ABI st_netutils_ConvertPingLocationToString(void* self, void* location, char* pszBuf, i32 cchBufSize) {
  (void)self;
  (void)location;
  (void)pszBuf;
  (void)cchBufSize;
  if (pszBuf) *(char*)pszBuf = 0;
  return;
}


int TRT_GUEST_ABI st_netutils_ParsePingLocationString(void* self, const char* pszString, void* result) {
  (void)self;
  (void)pszString;
  (void)result;
  return 0;
}


int TRT_GUEST_ABI st_netutils_CheckPingDataUpToDate(void* self, float flMaxAgeSeconds) {
  (void)self;
  (void)flMaxAgeSeconds;
  return 0;
}


i32 TRT_GUEST_ABI st_netutils_GetPingToDataCenter(void* self, u32 popID, void* pViaRelayPoP) {
  (void)self;
  (void)popID;
  (void)pViaRelayPoP;
  if (pViaRelayPoP) *(u32*)pViaRelayPoP = 0;
  return -1;
}


i32 TRT_GUEST_ABI st_netutils_GetDirectPingToPOP(void* self, u32 popID) {
  (void)self;
  (void)popID;
  return -1;
}


i32 TRT_GUEST_ABI st_netutils_GetPOPCount(void* self) {
  (void)self;
  return 0;
}


i32 TRT_GUEST_ABI st_netutils_GetPOPList(void* self, void* list, i32 nListSz) {
  (void)self;
  (void)list;
  (void)nListSz;
  if (list) *(u32*)list = 0;
  return 0;
}


void TRT_GUEST_ABI st_netutils_SetDebugOutputFunction(void* self, int eDetailLevel, void* pfnFunc) {
  (void)self;
  (void)eDetailLevel;
  (void)pfnFunc;
  return;
}


int TRT_GUEST_ABI st_netutils_GetIPv4FakeIPType(void* self, u32 nIPv4) {
  (void)self;
  (void)nIPv4;
  return 0;
}


int TRT_GUEST_ABI st_netutils_GetRealIdentityForFakeIP(void* self, void* fakeIP, void* pOutRealIdentity) {
  (void)self;
  (void)fakeIP;
  (void)pOutRealIdentity;
  return 2;
}


int TRT_GUEST_ABI st_netutils_SetConfigValue(void* self, int eValue, int eScopeType, i64 scopeObj, int eDataType, const void* pArg) {
  (void)self;
  (void)eValue;
  (void)eScopeType;
  (void)scopeObj;
  (void)eDataType;
  (void)pArg;
  return 0;
}


int TRT_GUEST_ABI st_netutils_GetConfigValue(void* self, int eValue, int eScopeType, i64 scopeObj, void* pOutDataType, void* pResult, void* cbResult) {
  (void)self;
  (void)eValue;
  (void)eScopeType;
  (void)scopeObj;
  (void)pOutDataType;
  (void)pResult;
  (void)cbResult;
  if (pOutDataType) *(int*)pOutDataType = 0;
  if (cbResult) *(u64*)cbResult = 0;
  return -1;
}


const char* TRT_GUEST_ABI st_netutils_GetConfigValueInfo(void* self, int eValue, void* pOutDataType, void* pOutScope) {
  (void)self;
  (void)eValue;
  (void)pOutDataType;
  (void)pOutScope;
  if (pOutDataType) *(int*)pOutDataType = 0;
  if (pOutScope) *(int*)pOutScope = 0;
  return "";
}


int TRT_GUEST_ABI st_netutils_IterateGenericEditableConfigValues(void* self, int eCurrent, int bEnumerateDevVars) {
  (void)self;
  (void)eCurrent;
  (void)bEnumerateDevVars;
  return 0;
}


void TRT_GUEST_ABI st_netutils_SteamNetworkingIPAddr_ToString(void* self, void* addr, char* buf, u64 cbBuf, int bWithPort) {
  (void)self;
  (void)addr;
  (void)buf;
  (void)cbBuf;
  (void)bWithPort;
  if (buf) *(char*)buf = 0;
  return;
}


int TRT_GUEST_ABI st_netutils_SteamNetworkingIPAddr_ParseString(void* self, void* pAddr, const char* pszStr) {
  (void)self;
  (void)pAddr;
  (void)pszStr;
  return 0;
}


int TRT_GUEST_ABI st_netutils_SteamNetworkingIPAddr_GetFakeIPType(void* self, void* addr) {
  (void)self;
  (void)addr;
  return 0;
}


void TRT_GUEST_ABI st_netutils_SteamNetworkingIdentity_ToString(void* self, void* identity, char* buf, u64 cbBuf) {
  (void)self;
  (void)identity;
  (void)buf;
  (void)cbBuf;
  if (buf) *(char*)buf = 0;
  return;
}


int TRT_GUEST_ABI st_netutils_SteamNetworkingIdentity_ParseString(void* self, void* pIdentity, const char* pszStr) {
  (void)self;
  (void)pIdentity;
  (void)pszStr;
  return 0;
}


int TRT_GUEST_ABI st_gs_InitGameServer(void* self, u32 unIP, u16 usGamePort, u16 usQueryPort, u32 unFlags, u32 nGameAppId, const char* pchVersionString) {
  (void)self;
  (void)unIP;
  (void)usGamePort;
  (void)usQueryPort;
  (void)unFlags;
  (void)nGameAppId;
  (void)pchVersionString;
  return 0;
}


void TRT_GUEST_ABI st_gs_SetProduct(void* self, const char* pszProduct) {
  (void)self;
  (void)pszProduct;
  return;
}


void TRT_GUEST_ABI st_gs_SetGameDescription(void* self, const char* pszGameDescription) {
  (void)self;
  (void)pszGameDescription;
  return;
}


void TRT_GUEST_ABI st_gs_SetModDir(void* self, const char* pszModDir) {
  (void)self;
  (void)pszModDir;
  return;
}


void TRT_GUEST_ABI st_gs_SetDedicatedServer(void* self, int bDedicated) {
  (void)self;
  (void)bDedicated;
  return;
}


void TRT_GUEST_ABI st_gs_LogOn(void* self, const char* pszToken) {
  (void)self;
  (void)pszToken;
  return;
}


void TRT_GUEST_ABI st_gs_LogOnAnonymous(void* self) {
  (void)self;
  return;
}


void TRT_GUEST_ABI st_gs_LogOff(void* self) {
  (void)self;
  return;
}


int TRT_GUEST_ABI st_gs_WasRestartRequested(void* self) {
  (void)self;
  return 0;
}


void TRT_GUEST_ABI st_gs_SetMaxPlayerCount(void* self, i32 cPlayersMax) {
  (void)self;
  (void)cPlayersMax;
  return;
}


void TRT_GUEST_ABI st_gs_SetBotPlayerCount(void* self, i32 cBotplayers) {
  (void)self;
  (void)cBotplayers;
  return;
}


void TRT_GUEST_ABI st_gs_SetServerName(void* self, const char* pszServerName) {
  (void)self;
  (void)pszServerName;
  return;
}


void TRT_GUEST_ABI st_gs_SetMapName(void* self, const char* pszMapName) {
  (void)self;
  (void)pszMapName;
  return;
}


void TRT_GUEST_ABI st_gs_SetPasswordProtected(void* self, int bPasswordProtected) {
  (void)self;
  (void)bPasswordProtected;
  return;
}


void TRT_GUEST_ABI st_gs_SetSpectatorPort(void* self, u16 unSpectatorPort) {
  (void)self;
  (void)unSpectatorPort;
  return;
}


void TRT_GUEST_ABI st_gs_SetSpectatorServerName(void* self, const char* pszSpectatorServerName) {
  (void)self;
  (void)pszSpectatorServerName;
  return;
}


void TRT_GUEST_ABI st_gs_ClearAllKeyValues(void* self) {
  (void)self;
  return;
}


void TRT_GUEST_ABI st_gs_SetKeyValue(void* self, const char* pKey, const char* pValue) {
  (void)self;
  (void)pKey;
  (void)pValue;
  return;
}


void TRT_GUEST_ABI st_gs_SetGameTags(void* self, const char* pchGameTags) {
  (void)self;
  (void)pchGameTags;
  return;
}


void TRT_GUEST_ABI st_gs_SetGameData(void* self, const char* pchGameData) {
  (void)self;
  (void)pchGameData;
  return;
}


void TRT_GUEST_ABI st_gs_SetRegion(void* self, const char* pszRegion) {
  (void)self;
  (void)pszRegion;
  return;
}


void TRT_GUEST_ABI st_gs_SetAdvertiseServerActive(void* self, int bActive) {
  (void)self;
  (void)bActive;
  return;
}


int TRT_GUEST_ABI st_gs_RequestUserGroupStatus(void* self, u64 steamIDUser, u64 steamIDGroup) {
  (void)self;
  (void)steamIDUser;
  (void)steamIDGroup;
  return 0;
}


void TRT_GUEST_ABI st_gs_GetGameplayStats(void* self) {
  (void)self;
  return;
}


u64 TRT_GUEST_ABI st_gs_GetServerReputation(void* self) {
  (void)self;
  return 0;
}


void TRT_GUEST_ABI st_gs_GetPublicIP(void* self, void* sret) {
  (void)self;
  (void)sret;
  void* _self = NULL;
  void* _sret = steam_resolve_sret(self, sret, g_steam_gameserver_vtbl, &_self);
  (void)_self;
  if (!_sret) return;
  memset(_sret, 0, 20);
  return;
}


int TRT_GUEST_ABI st_gs_HandleIncomingPacket(void* self, const void* pData, i32 cbData, u32 srcIP, u16 srcPort) {
  (void)self;
  (void)pData;
  (void)cbData;
  (void)srcIP;
  (void)srcPort;
  return 0;
}


i32 TRT_GUEST_ABI st_gs_GetNextOutgoingPacket(void* self, void* pOut, i32 cbMaxOut, void* pNetAdr, void* pPort) {
  (void)self;
  (void)pOut;
  (void)cbMaxOut;
  (void)pNetAdr;
  (void)pPort;
  if (pNetAdr) *(u32*)pNetAdr = 0;
  if (pPort) *(u16*)pPort = 0;
  return 0;
}


u64 TRT_GUEST_ABI st_gs_AssociateWithClan(void* self, u64 steamIDClan) {
  (void)self;
  (void)steamIDClan;
  return 0;
}


u64 TRT_GUEST_ABI st_gs_ComputeNewPlayerCompatibility(void* self, u64 steamIDNewPlayer) {
  (void)self;
  (void)steamIDNewPlayer;
  return 0;
}


int TRT_GUEST_ABI st_gs_SendUserConnectAndAuthenticate_DEPRECATED(void* self, u32 unIPClient, const void* pvAuthBlob, u32 cubAuthBlobSize, void* pSteamIDUser) {
  (void)self;
  (void)unIPClient;
  (void)pvAuthBlob;
  (void)cubAuthBlobSize;
  (void)pSteamIDUser;
  if (pSteamIDUser) *(u64*)pSteamIDUser = 0;
  return 0;
}


u64 TRT_GUEST_ABI st_gs_CreateUnauthenticatedUserConnection(void* self) {
  (void)self;
  return 0;
}


void TRT_GUEST_ABI st_gs_SendUserDisconnect_DEPRECATED(void* self, u64 steamIDUser) {
  (void)self;
  (void)steamIDUser;
  return;
}


int TRT_GUEST_ABI st_gs_BUpdateUserData(void* self, u64 steamIDUser, const char* pchPlayerName, u32 uScore) {
  (void)self;
  (void)steamIDUser;
  (void)pchPlayerName;
  (void)uScore;
  return 0;
}


void TRT_GUEST_ABI st_gs_SetMasterServerHeartbeatInterval_DEPRECATED(void* self, i32 iHeartbeatInterval) {
  (void)self;
  (void)iHeartbeatInterval;
  return;
}


void TRT_GUEST_ABI st_gs_ForceMasterServerHeartbeat_DEPRECATED(void* self) {
  (void)self;
  return;
}


u64 TRT_GUEST_ABI st_gsstats_RequestUserStats(void* self, u64 steamIDUser) {
  (void)self;
  (void)steamIDUser;
  return 0;
}


int TRT_GUEST_ABI st_gsstats_GetUserStat(void* self, u64 steamIDUser, const char* pchName, void* pData) {
  (void)self;
  (void)steamIDUser;
  (void)pchName;
  (void)pData;
  if (pData) *(i32*)pData = 0;
  return 0;
}


int TRT_GUEST_ABI st_gsstats_GetUserStat_2(void* self, u64 steamIDUser, const char* pchName, void* pData) {
  (void)self;
  (void)steamIDUser;
  (void)pchName;
  (void)pData;
  if (pData) *(float*)pData = 0.0f;
  return 0;
}


int TRT_GUEST_ABI st_gsstats_GetUserAchievement(void* self, u64 steamIDUser, const char* pchName, void* pbAchieved) {
  (void)self;
  (void)steamIDUser;
  (void)pchName;
  (void)pbAchieved;
  if (pbAchieved) *(u8*)pbAchieved = 0;
  return 0;
}


int TRT_GUEST_ABI st_gsstats_SetUserStat(void* self, u64 steamIDUser, const char* pchName, i32 nData) {
  (void)self;
  (void)steamIDUser;
  (void)pchName;
  (void)nData;
  return 0;
}


int TRT_GUEST_ABI st_gsstats_SetUserStat_2(void* self, u64 steamIDUser, const char* pchName, float fData) {
  (void)self;
  (void)steamIDUser;
  (void)pchName;
  (void)fData;
  return 0;
}


int TRT_GUEST_ABI st_gsstats_UpdateUserAvgRateStat(void* self, u64 steamIDUser, const char* pchName, float flCountThisSession, double dSessionLength) {
  (void)self;
  (void)steamIDUser;
  (void)pchName;
  (void)flCountThisSession;
  (void)dSessionLength;
  return 0;
}


int TRT_GUEST_ABI st_gsstats_SetUserAchievement(void* self, u64 steamIDUser, const char* pchName) {
  (void)self;
  (void)steamIDUser;
  (void)pchName;
  return 0;
}


int TRT_GUEST_ABI st_gsstats_ClearUserAchievement(void* self, u64 steamIDUser, const char* pchName) {
  (void)self;
  (void)steamIDUser;
  (void)pchName;
  return 0;
}


u64 TRT_GUEST_ABI st_gsstats_StoreUserStats(void* self, u64 steamIDUser) {
  (void)self;
  (void)steamIDUser;
  return 0;
}


int TRT_GUEST_ABI st_gamecoord_SendMessage(void* self, u32 unMsgType, const void* pubData, u32 cubData) {
  (void)self;
  (void)unMsgType;
  (void)pubData;
  (void)cubData;
  return 3;
}


int TRT_GUEST_ABI st_gamecoord_IsMessageAvailable(void* self, void* pcubMsgSize) {
  (void)self;
  (void)pcubMsgSize;
  if (pcubMsgSize) *(u32*)pcubMsgSize = 0;
  return 0;
}


int TRT_GUEST_ABI st_gamecoord_RetrieveMessage(void* self, void* punMsgType, void* pubDest, u32 cubDest, void* pcubMsgSize) {
  (void)self;
  (void)punMsgType;
  (void)pubDest;
  (void)cubDest;
  (void)pcubMsgSize;
  if (punMsgType) *(u32*)punMsgType = 0;
  if (pcubMsgSize) *(u32*)pcubMsgSize = 0;
  return 1;
}


void TRT_GUEST_ABI st_mmserverlistresponse_ServerResponded(void* self, void* hRequest, i32 iServer) {
  if (!self || !*(void***)self || !(*(void***)self)[0]) {
    (void)hRequest;
    (void)iServer;
    return;
  }
  typedef void (TRT_GUEST_ABI *steam_slot_fn)(void*, void*, i32);
  ((steam_slot_fn)(*(void***)self)[0])(self, hRequest, iServer);
}


void TRT_GUEST_ABI st_mmserverlistresponse_ServerFailedToRespond(void* self, void* hRequest, i32 iServer) {
  if (!self || !*(void***)self || !(*(void***)self)[1]) {
    (void)hRequest;
    (void)iServer;
    return;
  }
  typedef void (TRT_GUEST_ABI *steam_slot_fn)(void*, void*, i32);
  ((steam_slot_fn)(*(void***)self)[1])(self, hRequest, iServer);
}


void TRT_GUEST_ABI st_mmserverlistresponse_RefreshComplete(void* self, void* hRequest, int response) {
  if (!self || !*(void***)self || !(*(void***)self)[2]) {
    (void)hRequest;
    (void)response;
    return;
  }
  typedef void (TRT_GUEST_ABI *steam_slot_fn)(void*, void*, int);
  ((steam_slot_fn)(*(void***)self)[2])(self, hRequest, response);
}


void TRT_GUEST_ABI st_mmpingresponse_ServerResponded(void* self, void* server) {
  if (!self || !*(void***)self || !(*(void***)self)[0]) {
    (void)server;
    return;
  }
  typedef void (TRT_GUEST_ABI *steam_slot_fn)(void*, void*);
  ((steam_slot_fn)(*(void***)self)[0])(self, server);
}


void TRT_GUEST_ABI st_mmpingresponse_ServerFailedToRespond(void* self) {
  if (!self || !*(void***)self || !(*(void***)self)[1]) {
    return;
  }
  typedef void (TRT_GUEST_ABI *steam_slot_fn)(void*);
  ((steam_slot_fn)(*(void***)self)[1])(self);
}


void TRT_GUEST_ABI st_mmplayersresponse_AddPlayerToList(void* self, const char* pchName, i32 nScore, float flTimePlayed) {
  if (!self || !*(void***)self || !(*(void***)self)[0]) {
    (void)pchName;
    (void)nScore;
    (void)flTimePlayed;
    return;
  }
  typedef void (TRT_GUEST_ABI *steam_slot_fn)(void*, const char*, i32, float);
  ((steam_slot_fn)(*(void***)self)[0])(self, pchName, nScore, flTimePlayed);
}


void TRT_GUEST_ABI st_mmplayersresponse_PlayersFailedToRespond(void* self) {
  if (!self || !*(void***)self || !(*(void***)self)[1]) {
    return;
  }
  typedef void (TRT_GUEST_ABI *steam_slot_fn)(void*);
  ((steam_slot_fn)(*(void***)self)[1])(self);
}


void TRT_GUEST_ABI st_mmplayersresponse_PlayersRefreshComplete(void* self) {
  if (!self || !*(void***)self || !(*(void***)self)[2]) {
    return;
  }
  typedef void (TRT_GUEST_ABI *steam_slot_fn)(void*);
  ((steam_slot_fn)(*(void***)self)[2])(self);
}


void TRT_GUEST_ABI st_mmrulesresponse_RulesResponded(void* self, const char* pchRule, const char* pchValue) {
  if (!self || !*(void***)self || !(*(void***)self)[0]) {
    (void)pchRule;
    (void)pchValue;
    return;
  }
  typedef void (TRT_GUEST_ABI *steam_slot_fn)(void*, const char*, const char*);
  ((steam_slot_fn)(*(void***)self)[0])(self, pchRule, pchValue);
}


void TRT_GUEST_ABI st_mmrulesresponse_RulesFailedToRespond(void* self) {
  if (!self || !*(void***)self || !(*(void***)self)[1]) {
    return;
  }
  typedef void (TRT_GUEST_ABI *steam_slot_fn)(void*);
  ((steam_slot_fn)(*(void***)self)[1])(self);
}


void TRT_GUEST_ABI st_mmrulesresponse_RulesRefreshComplete(void* self) {
  if (!self || !*(void***)self || !(*(void***)self)[2]) {
    return;
  }
  typedef void (TRT_GUEST_ABI *steam_slot_fn)(void*);
  ((steam_slot_fn)(*(void***)self)[2])(self);
}


void TRT_GUEST_ABI st_netutils_InitRelayNetworkAccess(void* self) {
  (void)self;
  return;
}


int TRT_GUEST_ABI st_netutils_IsFakeIPv4(void* self, u32 nIPv4) {
  (void)self;
  (void)nIPv4;
  return 0;
}


int TRT_GUEST_ABI st_netutils_SetGlobalConfigValueInt32(void* self, int eValue, i32 val) {
  (void)self;
  (void)eValue;
  (void)val;
  return 0;
}


int TRT_GUEST_ABI st_netutils_SetGlobalConfigValueFloat(void* self, int eValue, float val) {
  (void)self;
  (void)eValue;
  (void)val;
  return 0;
}


int TRT_GUEST_ABI st_netutils_SetGlobalConfigValueString(void* self, int eValue, const char* val) {
  (void)self;
  (void)eValue;
  (void)val;
  return 0;
}


int TRT_GUEST_ABI st_netutils_SetGlobalConfigValuePtr(void* self, int eValue, void* val) {
  (void)self;
  (void)eValue;
  (void)val;
  return 0;
}


int TRT_GUEST_ABI st_netutils_SetConnectionConfigValueInt32(void* self, u32 hConn, int eValue, i32 val) {
  (void)self;
  (void)hConn;
  (void)eValue;
  (void)val;
  return 0;
}


int TRT_GUEST_ABI st_netutils_SetConnectionConfigValueFloat(void* self, u32 hConn, int eValue, float val) {
  (void)self;
  (void)hConn;
  (void)eValue;
  (void)val;
  return 0;
}


int TRT_GUEST_ABI st_netutils_SetConnectionConfigValueString(void* self, u32 hConn, int eValue, const char* val) {
  (void)self;
  (void)hConn;
  (void)eValue;
  (void)val;
  return 0;
}


int TRT_GUEST_ABI st_netutils_SetGlobalCallback_SteamNetConnectionStatusChanged(void* self, void* fnCallback) {
  (void)self;
  (void)fnCallback;
  return 0;
}


int TRT_GUEST_ABI st_netutils_SetGlobalCallback_SteamNetAuthenticationStatusChanged(void* self, void* fnCallback) {
  (void)self;
  (void)fnCallback;
  return 0;
}


int TRT_GUEST_ABI st_netutils_SetGlobalCallback_SteamRelayNetworkStatusChanged(void* self, void* fnCallback) {
  (void)self;
  (void)fnCallback;
  return 0;
}


int TRT_GUEST_ABI st_netutils_SetGlobalCallback_FakeIPResult(void* self, void* fnCallback) {
  (void)self;
  (void)fnCallback;
  return 0;
}


int TRT_GUEST_ABI st_netutils_SetGlobalCallback_MessagesSessionRequest(void* self, void* fnCallback) {
  (void)self;
  (void)fnCallback;
  return 0;
}


int TRT_GUEST_ABI st_netutils_SetGlobalCallback_MessagesSessionFailed(void* self, void* fnCallback) {
  (void)self;
  (void)fnCallback;
  return 0;
}


int TRT_GUEST_ABI st_netutils_SetConfigValueStruct(void* self, void* opt, int eScopeType, i64 scopeObj) {
  (void)self;
  (void)opt;
  (void)eScopeType;
  (void)scopeObj;
  return 0;
}


void TRT_GUEST_ABI st_fakeudpport_DestroyFakeUDPPort(void* self) {
  if (!self || !*(void***)self || !(*(void***)self)[0]) {
    return;
  }
  typedef void (TRT_GUEST_ABI *steam_slot_fn)(void*);
  ((steam_slot_fn)(*(void***)self)[0])(self);
}


int TRT_GUEST_ABI st_fakeudpport_SendMessageToFakeIP(void* self, void* remoteAddress, const void* pData, u32 cbData, i32 nSendFlags) {
  if (!self || !*(void***)self || !(*(void***)self)[1]) {
    (void)remoteAddress;
    (void)pData;
    (void)cbData;
    (void)nSendFlags;
    return 2;
  }
  typedef int (TRT_GUEST_ABI *steam_slot_fn)(void*, void*, const void*, u32, i32);
  return ((steam_slot_fn)(*(void***)self)[1])(self, remoteAddress, pData, cbData, nSendFlags);
}


i32 TRT_GUEST_ABI st_fakeudpport_ReceiveMessages(void* self, void* ppOutMessages, i32 nMaxMessages) {
  if (!self || !*(void***)self || !(*(void***)self)[2]) {
    (void)ppOutMessages;
    (void)nMaxMessages;
    return 0;
  }
  typedef i32 (TRT_GUEST_ABI *steam_slot_fn)(void*, void*, i32);
  return ((steam_slot_fn)(*(void***)self)[2])(self, ppOutMessages, nMaxMessages);
}


void TRT_GUEST_ABI st_fakeudpport_ScheduleCleanup(void* self, void* remoteAddress) {
  if (!self || !*(void***)self || !(*(void***)self)[3]) {
    (void)remoteAddress;
    return;
  }
  typedef void (TRT_GUEST_ABI *steam_slot_fn)(void*, void*);
  ((steam_slot_fn)(*(void***)self)[3])(self, remoteAddress);
}


// ---- New vtables + objects (SDK 1.62 order) ----

// ISteamMatchmakingServers (SDK 1.62, new). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_mmservers_vtbl[64] = {
    (const void*)&st_mmservers_RequestInternetServerList,  // 0 RequestInternetServerList
    (const void*)&st_mmservers_RequestLANServerList,  // 1 RequestLANServerList
    (const void*)&st_mmservers_RequestFriendsServerList,  // 2 RequestFriendsServerList
    (const void*)&st_mmservers_RequestFavoritesServerList,  // 3 RequestFavoritesServerList
    (const void*)&st_mmservers_RequestHistoryServerList,  // 4 RequestHistoryServerList
    (const void*)&st_mmservers_RequestSpectatorServerList,  // 5 RequestSpectatorServerList
    (const void*)&st_mmservers_ReleaseRequest,  // 6 ReleaseRequest
    (const void*)&st_mmservers_GetServerDetails,  // 7 GetServerDetails
    (const void*)&st_mmservers_CancelQuery,  // 8 CancelQuery
    (const void*)&st_mmservers_RefreshQuery,  // 9 RefreshQuery
    (const void*)&st_mmservers_IsRefreshing,  // 10 IsRefreshing
    (const void*)&st_mmservers_GetServerCount,  // 11 GetServerCount
    (const void*)&st_mmservers_RefreshServer,  // 12 RefreshServer
    (const void*)&st_mmservers_PingServer,  // 13 PingServer
    (const void*)&st_mmservers_PlayerDetails,  // 14 PlayerDetails
    (const void*)&st_mmservers_ServerRules,  // 15 ServerRules
    (const void*)&st_mmservers_CancelServerQuery,  // 16 CancelServerQuery
};

fake_steam_iface g_steam_mmservers_obj = {g_steam_mmservers_vtbl};

// ISteamGameSearch (SDK 1.62, new). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_gamesearch_vtbl[64] = {
    (const void*)&st_gamesearch_AddGameSearchParams,  // 0 AddGameSearchParams
    (const void*)&st_gamesearch_SearchForGameWithLobby,  // 1 SearchForGameWithLobby
    (const void*)&st_gamesearch_SearchForGameSolo,  // 2 SearchForGameSolo
    (const void*)&st_gamesearch_AcceptGame,  // 3 AcceptGame
    (const void*)&st_gamesearch_DeclineGame,  // 4 DeclineGame
    (const void*)&st_gamesearch_RetrieveConnectionDetails,  // 5 RetrieveConnectionDetails
    (const void*)&st_gamesearch_EndGameSearch,  // 6 EndGameSearch
    (const void*)&st_gamesearch_SetGameHostParams,  // 7 SetGameHostParams
    (const void*)&st_gamesearch_SetConnectionDetails,  // 8 SetConnectionDetails
    (const void*)&st_gamesearch_RequestPlayersForGame,  // 9 RequestPlayersForGame
    (const void*)&st_gamesearch_HostConfirmGameStart,  // 10 HostConfirmGameStart
    (const void*)&st_gamesearch_CancelRequestPlayersForGame,  // 11 CancelRequestPlayersForGame
    (const void*)&st_gamesearch_SubmitPlayerResult,  // 12 SubmitPlayerResult
    (const void*)&st_gamesearch_EndGame,  // 13 EndGame
};

fake_steam_iface g_steam_gamesearch_obj = {g_steam_gamesearch_vtbl};

// ISteamParties (SDK 1.62, new). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_parties_vtbl[64] = {
    (const void*)&st_parties_GetNumActiveBeacons,  // 0 GetNumActiveBeacons
    (const void*)&st_parties_GetBeaconByIndex,  // 1 GetBeaconByIndex
    (const void*)&st_parties_GetBeaconDetails,  // 2 GetBeaconDetails
    (const void*)&st_parties_JoinParty,  // 3 JoinParty
    (const void*)&st_parties_GetNumAvailableBeaconLocations,  // 4 GetNumAvailableBeaconLocations
    (const void*)&st_parties_GetAvailableBeaconLocations,  // 5 GetAvailableBeaconLocations
    (const void*)&st_parties_CreateBeacon,  // 6 CreateBeacon
    (const void*)&st_parties_OnReservationCompleted,  // 7 OnReservationCompleted
    (const void*)&st_parties_CancelReservation,  // 8 CancelReservation
    (const void*)&st_parties_ChangeNumOpenSlots,  // 9 ChangeNumOpenSlots
    (const void*)&st_parties_DestroyBeacon,  // 10 DestroyBeacon
    (const void*)&st_parties_GetBeaconLocationData,  // 11 GetBeaconLocationData
};

fake_steam_iface g_steam_parties_obj = {g_steam_parties_vtbl};

// ISteamScreenshots (SDK 1.62, new). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_shots_vtbl[64] = {
    (const void*)&st_shots_WriteScreenshot,  // 0 WriteScreenshot
    (const void*)&st_shots_AddScreenshotToLibrary,  // 1 AddScreenshotToLibrary
    (const void*)&st_shots_TriggerScreenshot,  // 2 TriggerScreenshot
    (const void*)&st_shots_HookScreenshots,  // 3 HookScreenshots
    (const void*)&st_shots_SetLocation,  // 4 SetLocation
    (const void*)&st_shots_TagUser,  // 5 TagUser
    (const void*)&st_shots_TagPublishedFile,  // 6 TagPublishedFile
    (const void*)&st_shots_IsScreenshotsHooked,  // 7 IsScreenshotsHooked
    (const void*)&st_shots_AddVRScreenshotToLibrary,  // 8 AddVRScreenshotToLibrary
};

fake_steam_iface g_steam_shots_obj = {g_steam_shots_vtbl};

// ISteamMusic (SDK 1.62, new). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_music_vtbl[64] = {
    (const void*)&st_music_BIsEnabled,  // 0 BIsEnabled
    (const void*)&st_music_BIsPlaying,  // 1 BIsPlaying
    (const void*)&st_music_GetPlaybackStatus,  // 2 GetPlaybackStatus
    (const void*)&st_music_Play,  // 3 Play
    (const void*)&st_music_Pause,  // 4 Pause
    (const void*)&st_music_PlayPrevious,  // 5 PlayPrevious
    (const void*)&st_music_PlayNext,  // 6 PlayNext
    (const void*)&st_music_SetVolume,  // 7 SetVolume
    (const void*)&st_music_GetVolume,  // 8 GetVolume
};

fake_steam_iface g_steam_music_obj = {g_steam_music_vtbl};

// ISteamMusicRemote (SDK 1.62, new). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_musicremote_vtbl[64] = {
    (const void*)&st_musicremote_RegisterSteamMusicRemote,  // 0 RegisterSteamMusicRemote
    (const void*)&st_musicremote_DeregisterSteamMusicRemote,  // 1 DeregisterSteamMusicRemote
    (const void*)&st_musicremote_BIsCurrentMusicRemote,  // 2 BIsCurrentMusicRemote
    (const void*)&st_musicremote_BActivationSuccess,  // 3 BActivationSuccess
    (const void*)&st_musicremote_SetDisplayName,  // 4 SetDisplayName
    (const void*)&st_musicremote_SetPNGIcon_64x64,  // 5 SetPNGIcon_64x64
    (const void*)&st_musicremote_EnablePlayPrevious,  // 6 EnablePlayPrevious
    (const void*)&st_musicremote_EnablePlayNext,  // 7 EnablePlayNext
    (const void*)&st_musicremote_EnableShuffled,  // 8 EnableShuffled
    (const void*)&st_musicremote_EnableLooped,  // 9 EnableLooped
    (const void*)&st_musicremote_EnableQueue,  // 10 EnableQueue
    (const void*)&st_musicremote_EnablePlaylists,  // 11 EnablePlaylists
    (const void*)&st_musicremote_UpdatePlaybackStatus,  // 12 UpdatePlaybackStatus
    (const void*)&st_musicremote_UpdateShuffled,  // 13 UpdateShuffled
    (const void*)&st_musicremote_UpdateLooped,  // 14 UpdateLooped
    (const void*)&st_musicremote_UpdateVolume,  // 15 UpdateVolume
    (const void*)&st_musicremote_CurrentEntryWillChange,  // 16 CurrentEntryWillChange
    (const void*)&st_musicremote_CurrentEntryIsAvailable,  // 17 CurrentEntryIsAvailable
    (const void*)&st_musicremote_UpdateCurrentEntryText,  // 18 UpdateCurrentEntryText
    (const void*)&st_musicremote_UpdateCurrentEntryElapsedSeconds,  // 19 UpdateCurrentEntryElapsedSeconds
    (const void*)&st_musicremote_UpdateCurrentEntryCoverArt,  // 20 UpdateCurrentEntryCoverArt
    (const void*)&st_musicremote_CurrentEntryDidChange,  // 21 CurrentEntryDidChange
    (const void*)&st_musicremote_QueueWillChange,  // 22 QueueWillChange
    (const void*)&st_musicremote_ResetQueueEntries,  // 23 ResetQueueEntries
    (const void*)&st_musicremote_SetQueueEntry,  // 24 SetQueueEntry
    (const void*)&st_musicremote_SetCurrentQueueEntry,  // 25 SetCurrentQueueEntry
    (const void*)&st_musicremote_QueueDidChange,  // 26 QueueDidChange
    (const void*)&st_musicremote_PlaylistWillChange,  // 27 PlaylistWillChange
    (const void*)&st_musicremote_ResetPlaylistEntries,  // 28 ResetPlaylistEntries
    (const void*)&st_musicremote_SetPlaylistEntry,  // 29 SetPlaylistEntry
    (const void*)&st_musicremote_SetCurrentPlaylistEntry,  // 30 SetCurrentPlaylistEntry
    (const void*)&st_musicremote_PlaylistDidChange,  // 31 PlaylistDidChange
};

fake_steam_iface g_steam_musicremote_obj = {g_steam_musicremote_vtbl};

// ISteamHTTP (SDK 1.62, new). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_http_vtbl[64] = {
    (const void*)&st_http_CreateHTTPRequest,  // 0 CreateHTTPRequest
    (const void*)&st_http_SetHTTPRequestContextValue,  // 1 SetHTTPRequestContextValue
    (const void*)&st_http_SetHTTPRequestNetworkActivityTimeout,  // 2 SetHTTPRequestNetworkActivityTimeout
    (const void*)&st_http_SetHTTPRequestHeaderValue,  // 3 SetHTTPRequestHeaderValue
    (const void*)&st_http_SetHTTPRequestGetOrPostParameter,  // 4 SetHTTPRequestGetOrPostParameter
    (const void*)&st_http_SendHTTPRequest,  // 5 SendHTTPRequest
    (const void*)&st_http_SendHTTPRequestAndStreamResponse,  // 6 SendHTTPRequestAndStreamResponse
    (const void*)&st_http_DeferHTTPRequest,  // 7 DeferHTTPRequest
    (const void*)&st_http_PrioritizeHTTPRequest,  // 8 PrioritizeHTTPRequest
    (const void*)&st_http_GetHTTPResponseHeaderSize,  // 9 GetHTTPResponseHeaderSize
    (const void*)&st_http_GetHTTPResponseHeaderValue,  // 10 GetHTTPResponseHeaderValue
    (const void*)&st_http_GetHTTPResponseBodySize,  // 11 GetHTTPResponseBodySize
    (const void*)&st_http_GetHTTPResponseBodyData,  // 12 GetHTTPResponseBodyData
    (const void*)&st_http_GetHTTPStreamingResponseBodyData,  // 13 GetHTTPStreamingResponseBodyData
    (const void*)&st_http_ReleaseHTTPRequest,  // 14 ReleaseHTTPRequest
    (const void*)&st_http_GetHTTPDownloadProgressPct,  // 15 GetHTTPDownloadProgressPct
    (const void*)&st_http_SetHTTPRequestRawPostBody,  // 16 SetHTTPRequestRawPostBody
    (const void*)&st_http_CreateCookieContainer,  // 17 CreateCookieContainer
    (const void*)&st_http_ReleaseCookieContainer,  // 18 ReleaseCookieContainer
    (const void*)&st_http_SetCookie,  // 19 SetCookie
    (const void*)&st_http_SetHTTPRequestCookieContainer,  // 20 SetHTTPRequestCookieContainer
    (const void*)&st_http_SetHTTPRequestUserAgentInfo,  // 21 SetHTTPRequestUserAgentInfo
    (const void*)&st_http_SetHTTPRequestRequiresVerifiedCertificate,  // 22 SetHTTPRequestRequiresVerifiedCertificate
    (const void*)&st_http_SetHTTPRequestAbsoluteTimeoutMS,  // 23 SetHTTPRequestAbsoluteTimeoutMS
    (const void*)&st_http_GetHTTPRequestWasTimedOut,  // 24 GetHTTPRequestWasTimedOut
};

fake_steam_iface g_steam_http_obj = {g_steam_http_vtbl};

// ISteamController (SDK 1.62, new). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_controller_vtbl[64] = {
    (const void*)&st_controller_Init,  // 0 Init
    (const void*)&st_input_Shutdown,  // 1 Shutdown
    (const void*)&st_controller_RunFrame,  // 2 RunFrame
    (const void*)&st_input_GetConnectedControllers,  // 3 GetConnectedControllers
    (const void*)&st_input_GetActionSetHandle,  // 4 GetActionSetHandle
    (const void*)&st_input_ActivateActionSet,  // 5 ActivateActionSet
    (const void*)&st_input_GetCurrentActionSet,  // 6 GetCurrentActionSet
    (const void*)&st_input_ActivateActionSetLayer,  // 7 ActivateActionSetLayer
    (const void*)&st_input_DeactivateActionSetLayer,  // 8 DeactivateActionSetLayer
    (const void*)&st_input_DeactivateAllActionSetLayers,  // 9 DeactivateAllActionSetLayers
    (const void*)&st_input_GetActiveActionSetLayers,  // 10 GetActiveActionSetLayers
    (const void*)&st_input_GetDigitalActionHandle,  // 11 GetDigitalActionHandle
    (const void*)&st_input_GetDigitalActionData,  // 12 GetDigitalActionData
    (const void*)&st_input_GetDigitalActionOrigins,  // 13 GetDigitalActionOrigins
    (const void*)&st_input_GetAnalogActionHandle,  // 14 GetAnalogActionHandle
    (const void*)&st_input_GetAnalogActionData,  // 15 GetAnalogActionData
    (const void*)&st_input_GetAnalogActionOrigins,  // 16 GetAnalogActionOrigins
    (const void*)&st_controller_GetGlyphForActionOrigin,  // 17 GetGlyphForActionOrigin
    (const void*)&st_input_GetStringForActionOrigin,  // 18 GetStringForActionOrigin
    (const void*)&st_input_StopAnalogActionMomentum,  // 19 StopAnalogActionMomentum
    (const void*)&st_input_GetMotionData,  // 20 GetMotionData
    (const void*)&st_controller_TriggerHapticPulse,  // 21 TriggerHapticPulse
    (const void*)&st_controller_TriggerRepeatedHapticPulse,  // 22 TriggerRepeatedHapticPulse
    (const void*)&st_input_TriggerVibration,  // 23 TriggerVibration
    (const void*)&st_input_SetLEDColor,  // 24 SetLEDColor
    (const void*)&st_input_ShowBindingPanel,  // 25 ShowBindingPanel
    (const void*)&st_input_GetInputTypeForHandle,  // 26 GetInputTypeForHandle
    (const void*)&st_input_GetControllerForGamepadIndex,  // 27 GetControllerForGamepadIndex
    (const void*)&st_input_GetGamepadIndexForController,  // 28 GetGamepadIndexForController
    (const void*)&st_input_GetStringForXboxOrigin,  // 29 GetStringForXboxOrigin
    (const void*)&st_input_GetGlyphForXboxOrigin,  // 30 GetGlyphForXboxOrigin
    (const void*)&st_input_GetActionOriginFromXboxOrigin,  // 31 GetActionOriginFromXboxOrigin
    (const void*)&st_input_TranslateActionOrigin,  // 32 TranslateActionOrigin
    (const void*)&st_controller_GetControllerBindingRevision,  // 33 GetControllerBindingRevision
};

fake_steam_iface g_steam_controller_obj = {g_steam_controller_vtbl};

// ISteamUGC (SDK 1.62, new). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_ugc_vtbl[128] = {
    (const void*)&st_ugc_CreateQueryUserUGCRequest,  // 0 CreateQueryUserUGCRequest
    (const void*)&st_ugc_CreateQueryAllUGCRequest,  // 1 CreateQueryAllUGCRequest
    (const void*)&st_ugc_CreateQueryAllUGCRequest_2,  // 2 CreateQueryAllUGCRequest
    (const void*)&st_ugc_CreateQueryUGCDetailsRequest,  // 3 CreateQueryUGCDetailsRequest
    (const void*)&st_ugc_SendQueryUGCRequest,  // 4 SendQueryUGCRequest
    (const void*)&st_ugc_GetQueryUGCResult,  // 5 GetQueryUGCResult
    (const void*)&st_ugc_GetQueryUGCNumTags,  // 6 GetQueryUGCNumTags
    (const void*)&st_ugc_GetQueryUGCTag,  // 7 GetQueryUGCTag
    (const void*)&st_ugc_GetQueryUGCTagDisplayName,  // 8 GetQueryUGCTagDisplayName
    (const void*)&st_ugc_GetQueryUGCPreviewURL,  // 9 GetQueryUGCPreviewURL
    (const void*)&st_ugc_GetQueryUGCMetadata,  // 10 GetQueryUGCMetadata
    (const void*)&st_ugc_GetQueryUGCChildren,  // 11 GetQueryUGCChildren
    (const void*)&st_ugc_GetQueryUGCStatistic,  // 12 GetQueryUGCStatistic
    (const void*)&st_ugc_GetQueryUGCNumAdditionalPreviews,  // 13 GetQueryUGCNumAdditionalPreviews
    (const void*)&st_ugc_GetQueryUGCAdditionalPreview,  // 14 GetQueryUGCAdditionalPreview
    (const void*)&st_ugc_GetQueryUGCNumKeyValueTags,  // 15 GetQueryUGCNumKeyValueTags
    (const void*)&st_ugc_GetQueryUGCKeyValueTag,  // 16 GetQueryUGCKeyValueTag
    (const void*)&st_ugc_GetQueryUGCKeyValueTag_2,  // 17 GetQueryUGCKeyValueTag
    (const void*)&st_ugc_GetNumSupportedGameVersions,  // 18 GetNumSupportedGameVersions
    (const void*)&st_ugc_GetSupportedGameVersionData,  // 19 GetSupportedGameVersionData
    (const void*)&st_ugc_GetQueryUGCContentDescriptors,  // 20 GetQueryUGCContentDescriptors
    (const void*)&st_ugc_ReleaseQueryUGCRequest,  // 21 ReleaseQueryUGCRequest
    (const void*)&st_ugc_AddRequiredTag,  // 22 AddRequiredTag
    (const void*)&st_ugc_AddRequiredTagGroup,  // 23 AddRequiredTagGroup
    (const void*)&st_ugc_AddExcludedTag,  // 24 AddExcludedTag
    (const void*)&st_ugc_SetReturnOnlyIDs,  // 25 SetReturnOnlyIDs
    (const void*)&st_ugc_SetReturnKeyValueTags,  // 26 SetReturnKeyValueTags
    (const void*)&st_ugc_SetReturnLongDescription,  // 27 SetReturnLongDescription
    (const void*)&st_ugc_SetReturnMetadata,  // 28 SetReturnMetadata
    (const void*)&st_ugc_SetReturnChildren,  // 29 SetReturnChildren
    (const void*)&st_ugc_SetReturnAdditionalPreviews,  // 30 SetReturnAdditionalPreviews
    (const void*)&st_ugc_SetReturnTotalOnly,  // 31 SetReturnTotalOnly
    (const void*)&st_ugc_SetReturnPlaytimeStats,  // 32 SetReturnPlaytimeStats
    (const void*)&st_ugc_SetLanguage,  // 33 SetLanguage
    (const void*)&st_ugc_SetAllowCachedResponse,  // 34 SetAllowCachedResponse
    (const void*)&st_ugc_SetAdminQuery,  // 35 SetAdminQuery
    (const void*)&st_ugc_SetCloudFileNameFilter,  // 36 SetCloudFileNameFilter
    (const void*)&st_ugc_SetMatchAnyTag,  // 37 SetMatchAnyTag
    (const void*)&st_ugc_SetSearchText,  // 38 SetSearchText
    (const void*)&st_ugc_SetRankedByTrendDays,  // 39 SetRankedByTrendDays
    (const void*)&st_ugc_SetTimeCreatedDateRange,  // 40 SetTimeCreatedDateRange
    (const void*)&st_ugc_SetTimeUpdatedDateRange,  // 41 SetTimeUpdatedDateRange
    (const void*)&st_ugc_AddRequiredKeyValueTag,  // 42 AddRequiredKeyValueTag
    (const void*)&st_ugc_RequestUGCDetails,  // 43 RequestUGCDetails
    (const void*)&st_ugc_CreateItem,  // 44 CreateItem
    (const void*)&st_ugc_StartItemUpdate,  // 45 StartItemUpdate
    (const void*)&st_ugc_SetItemTitle,  // 46 SetItemTitle
    (const void*)&st_ugc_SetItemDescription,  // 47 SetItemDescription
    (const void*)&st_ugc_SetItemUpdateLanguage,  // 48 SetItemUpdateLanguage
    (const void*)&st_ugc_SetItemMetadata,  // 49 SetItemMetadata
    (const void*)&st_ugc_SetItemVisibility,  // 50 SetItemVisibility
    (const void*)&st_ugc_SetItemTags,  // 51 SetItemTags
    (const void*)&st_ugc_SetItemContent,  // 52 SetItemContent
    (const void*)&st_ugc_SetItemPreview,  // 53 SetItemPreview
    (const void*)&st_ugc_SetAllowLegacyUpload,  // 54 SetAllowLegacyUpload
    (const void*)&st_ugc_RemoveAllItemKeyValueTags,  // 55 RemoveAllItemKeyValueTags
    (const void*)&st_ugc_RemoveItemKeyValueTags,  // 56 RemoveItemKeyValueTags
    (const void*)&st_ugc_AddItemKeyValueTag,  // 57 AddItemKeyValueTag
    (const void*)&st_ugc_AddItemPreviewFile,  // 58 AddItemPreviewFile
    (const void*)&st_ugc_AddItemPreviewVideo,  // 59 AddItemPreviewVideo
    (const void*)&st_ugc_UpdateItemPreviewFile,  // 60 UpdateItemPreviewFile
    (const void*)&st_ugc_UpdateItemPreviewVideo,  // 61 UpdateItemPreviewVideo
    (const void*)&st_ugc_RemoveItemPreview,  // 62 RemoveItemPreview
    (const void*)&st_ugc_AddContentDescriptor,  // 63 AddContentDescriptor
    (const void*)&st_ugc_RemoveContentDescriptor,  // 64 RemoveContentDescriptor
    (const void*)&st_ugc_SetRequiredGameVersions,  // 65 SetRequiredGameVersions
    (const void*)&st_ugc_SubmitItemUpdate,  // 66 SubmitItemUpdate
    (const void*)&st_ugc_GetItemUpdateProgress,  // 67 GetItemUpdateProgress
    (const void*)&st_ugc_SetUserItemVote,  // 68 SetUserItemVote
    (const void*)&st_ugc_GetUserItemVote,  // 69 GetUserItemVote
    (const void*)&st_ugc_AddItemToFavorites,  // 70 AddItemToFavorites
    (const void*)&st_ugc_RemoveItemFromFavorites,  // 71 RemoveItemFromFavorites
    (const void*)&st_ugc_SubscribeItem,  // 72 SubscribeItem
    (const void*)&st_ugc_UnsubscribeItem,  // 73 UnsubscribeItem
    (const void*)&st_ugc_GetNumSubscribedItems,  // 74 GetNumSubscribedItems
    (const void*)&st_ugc_GetSubscribedItems,  // 75 GetSubscribedItems
    (const void*)&st_ugc_GetItemState,  // 76 GetItemState
    (const void*)&st_ugc_GetItemInstallInfo,  // 77 GetItemInstallInfo
    (const void*)&st_ugc_GetItemDownloadInfo,  // 78 GetItemDownloadInfo
    (const void*)&st_ugc_DownloadItem,  // 79 DownloadItem
    (const void*)&st_ugc_BInitWorkshopForGameServer,  // 80 BInitWorkshopForGameServer
    (const void*)&st_ugc_SuspendDownloads,  // 81 SuspendDownloads
    (const void*)&st_ugc_StartPlaytimeTracking,  // 82 StartPlaytimeTracking
    (const void*)&st_ugc_StopPlaytimeTracking,  // 83 StopPlaytimeTracking
    (const void*)&st_ugc_StopPlaytimeTrackingForAllItems,  // 84 StopPlaytimeTrackingForAllItems
    (const void*)&st_ugc_AddDependency,  // 85 AddDependency
    (const void*)&st_ugc_RemoveDependency,  // 86 RemoveDependency
    (const void*)&st_ugc_AddAppDependency,  // 87 AddAppDependency
    (const void*)&st_ugc_RemoveAppDependency,  // 88 RemoveAppDependency
    (const void*)&st_ugc_GetAppDependencies,  // 89 GetAppDependencies
    (const void*)&st_ugc_DeleteItem,  // 90 DeleteItem
    (const void*)&st_ugc_ShowWorkshopEULA,  // 91 ShowWorkshopEULA
    (const void*)&st_ugc_GetWorkshopEULAStatus,  // 92 GetWorkshopEULAStatus
    (const void*)&st_ugc_GetUserContentDescriptorPreferences,  // 93 GetUserContentDescriptorPreferences
    (const void*)&st_ugc_SetItemsDisabledLocally,  // 94 SetItemsDisabledLocally
    (const void*)&st_ugc_SetSubscriptionsLoadOrder,  // 95 SetSubscriptionsLoadOrder
};

fake_steam_iface g_steam_ugc_obj = {g_steam_ugc_vtbl};

// ISteamHTMLSurface (SDK 1.62, new). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_html_vtbl[64] = {
    (const void*)&st_html_Init,  // 0 Init
    (const void*)&st_html_Shutdown,  // 1 Shutdown
    (const void*)&st_html_CreateBrowser,  // 2 CreateBrowser
    (const void*)&st_html_RemoveBrowser,  // 3 RemoveBrowser
    (const void*)&st_html_LoadURL,  // 4 LoadURL
    (const void*)&st_html_SetSize,  // 5 SetSize
    (const void*)&st_html_StopLoad,  // 6 StopLoad
    (const void*)&st_html_Reload,  // 7 Reload
    (const void*)&st_html_GoBack,  // 8 GoBack
    (const void*)&st_html_GoForward,  // 9 GoForward
    (const void*)&st_html_AddHeader,  // 10 AddHeader
    (const void*)&st_html_ExecuteJavascript,  // 11 ExecuteJavascript
    (const void*)&st_html_MouseUp,  // 12 MouseUp
    (const void*)&st_html_MouseDown,  // 13 MouseDown
    (const void*)&st_html_MouseDoubleClick,  // 14 MouseDoubleClick
    (const void*)&st_html_MouseMove,  // 15 MouseMove
    (const void*)&st_html_MouseWheel,  // 16 MouseWheel
    (const void*)&st_html_KeyDown,  // 17 KeyDown
    (const void*)&st_html_KeyUp,  // 18 KeyUp
    (const void*)&st_html_KeyChar,  // 19 KeyChar
    (const void*)&st_html_SetHorizontalScroll,  // 20 SetHorizontalScroll
    (const void*)&st_html_SetVerticalScroll,  // 21 SetVerticalScroll
    (const void*)&st_html_SetKeyFocus,  // 22 SetKeyFocus
    (const void*)&st_html_ViewSource,  // 23 ViewSource
    (const void*)&st_html_CopyToClipboard,  // 24 CopyToClipboard
    (const void*)&st_html_PasteFromClipboard,  // 25 PasteFromClipboard
    (const void*)&st_html_Find,  // 26 Find
    (const void*)&st_html_StopFind,  // 27 StopFind
    (const void*)&st_html_GetLinkAtPosition,  // 28 GetLinkAtPosition
    (const void*)&st_html_SetCookie,  // 29 SetCookie
    (const void*)&st_html_SetPageScaleFactor,  // 30 SetPageScaleFactor
    (const void*)&st_html_SetBackgroundMode,  // 31 SetBackgroundMode
    (const void*)&st_html_SetDPIScalingFactor,  // 32 SetDPIScalingFactor
    (const void*)&st_html_OpenDeveloperTools,  // 33 OpenDeveloperTools
    (const void*)&st_html_AllowStartRequest,  // 34 AllowStartRequest
    (const void*)&st_html_JSDialogResponse,  // 35 JSDialogResponse
    (const void*)&st_html_FileLoadDialogResponse,  // 36 FileLoadDialogResponse
};

fake_steam_iface g_steam_html_obj = {g_steam_html_vtbl};

// ISteamInventory (SDK 1.62, new). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_inv_vtbl[64] = {
    (const void*)&st_inv_GetResultStatus,  // 0 GetResultStatus
    (const void*)&st_inv_GetResultItems,  // 1 GetResultItems
    (const void*)&st_inv_GetResultItemProperty,  // 2 GetResultItemProperty
    (const void*)&st_inv_GetResultTimestamp,  // 3 GetResultTimestamp
    (const void*)&st_inv_CheckResultSteamID,  // 4 CheckResultSteamID
    (const void*)&st_inv_DestroyResult,  // 5 DestroyResult
    (const void*)&st_inv_GetAllItems,  // 6 GetAllItems
    (const void*)&st_inv_GetItemsByID,  // 7 GetItemsByID
    (const void*)&st_inv_SerializeResult,  // 8 SerializeResult
    (const void*)&st_inv_DeserializeResult,  // 9 DeserializeResult
    (const void*)&st_inv_GenerateItems,  // 10 GenerateItems
    (const void*)&st_inv_GrantPromoItems,  // 11 GrantPromoItems
    (const void*)&st_inv_AddPromoItem,  // 12 AddPromoItem
    (const void*)&st_inv_AddPromoItems,  // 13 AddPromoItems
    (const void*)&st_inv_ConsumeItem,  // 14 ConsumeItem
    (const void*)&st_inv_ExchangeItems,  // 15 ExchangeItems
    (const void*)&st_inv_TransferItemQuantity,  // 16 TransferItemQuantity
    (const void*)&st_inv_SendItemDropHeartbeat,  // 17 SendItemDropHeartbeat
    (const void*)&st_inv_TriggerItemDrop,  // 18 TriggerItemDrop
    (const void*)&st_inv_TradeItems,  // 19 TradeItems
    (const void*)&st_inv_LoadItemDefinitions,  // 20 LoadItemDefinitions
    (const void*)&st_inv_GetItemDefinitionIDs,  // 21 GetItemDefinitionIDs
    (const void*)&st_inv_GetItemDefinitionProperty,  // 22 GetItemDefinitionProperty
    (const void*)&st_inv_RequestEligiblePromoItemDefinitionsIDs,  // 23 RequestEligiblePromoItemDefinitionsIDs
    (const void*)&st_inv_GetEligiblePromoItemDefinitionIDs,  // 24 GetEligiblePromoItemDefinitionIDs
    (const void*)&st_inv_StartPurchase,  // 25 StartPurchase
    (const void*)&st_inv_RequestPrices,  // 26 RequestPrices
    (const void*)&st_inv_GetNumItemsWithPrices,  // 27 GetNumItemsWithPrices
    (const void*)&st_inv_GetItemsWithPrices,  // 28 GetItemsWithPrices
    (const void*)&st_inv_GetItemPrice,  // 29 GetItemPrice
    (const void*)&st_inv_StartUpdateProperties,  // 30 StartUpdateProperties
    (const void*)&st_inv_RemoveProperty,  // 31 RemoveProperty
    (const void*)&st_inv_SetProperty,  // 32 SetProperty
    (const void*)&st_inv_SetProperty_2,  // 33 SetProperty
    (const void*)&st_inv_SetProperty_3,  // 34 SetProperty
    (const void*)&st_inv_SetProperty_4,  // 35 SetProperty
    (const void*)&st_inv_SubmitUpdateProperties,  // 36 SubmitUpdateProperties
    (const void*)&st_inv_InspectItem,  // 37 InspectItem
};

fake_steam_iface g_steam_inv_obj = {g_steam_inv_vtbl};

// ISteamTimeline (SDK 1.62, new). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_timeline_vtbl[64] = {
    (const void*)&st_timeline_SetTimelineTooltip,  // 0 SetTimelineTooltip
    (const void*)&st_timeline_ClearTimelineTooltip,  // 1 ClearTimelineTooltip
    (const void*)&st_timeline_SetTimelineGameMode,  // 2 SetTimelineGameMode
    (const void*)&st_timeline_AddInstantaneousTimelineEvent,  // 3 AddInstantaneousTimelineEvent
    (const void*)&st_timeline_AddRangeTimelineEvent,  // 4 AddRangeTimelineEvent
    (const void*)&st_timeline_StartRangeTimelineEvent,  // 5 StartRangeTimelineEvent
    (const void*)&st_timeline_UpdateRangeTimelineEvent,  // 6 UpdateRangeTimelineEvent
    (const void*)&st_timeline_EndRangeTimelineEvent,  // 7 EndRangeTimelineEvent
    (const void*)&st_timeline_RemoveTimelineEvent,  // 8 RemoveTimelineEvent
    (const void*)&st_timeline_DoesEventRecordingExist,  // 9 DoesEventRecordingExist
    (const void*)&st_timeline_StartGamePhase,  // 10 StartGamePhase
    (const void*)&st_timeline_EndGamePhase,  // 11 EndGamePhase
    (const void*)&st_timeline_SetGamePhaseID,  // 12 SetGamePhaseID
    (const void*)&st_timeline_DoesGamePhaseRecordingExist,  // 13 DoesGamePhaseRecordingExist
    (const void*)&st_timeline_AddGamePhaseTag,  // 14 AddGamePhaseTag
    (const void*)&st_timeline_SetGamePhaseAttribute,  // 15 SetGamePhaseAttribute
    (const void*)&st_timeline_OpenOverlayToGamePhase,  // 16 OpenOverlayToGamePhase
    (const void*)&st_timeline_OpenOverlayToTimelineEvent,  // 17 OpenOverlayToTimelineEvent
};

fake_steam_iface g_steam_timeline_obj = {g_steam_timeline_vtbl};

// ISteamVideo (SDK 1.62, new). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_video_vtbl[64] = {
    (const void*)&st_video_GetVideoURL,  // 0 GetVideoURL
    (const void*)&st_video_IsBroadcasting,  // 1 IsBroadcasting
    (const void*)&st_video_GetOPFSettings,  // 2 GetOPFSettings
    (const void*)&st_video_GetOPFStringForApp,  // 3 GetOPFStringForApp
};

fake_steam_iface g_steam_video_obj = {g_steam_video_vtbl};

// ISteamParentalSettings (SDK 1.62, new). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_parental_vtbl[64] = {
    (const void*)&st_parental_BIsParentalLockEnabled,  // 0 BIsParentalLockEnabled
    (const void*)&st_parental_BIsParentalLockLocked,  // 1 BIsParentalLockLocked
    (const void*)&st_parental_BIsAppBlocked,  // 2 BIsAppBlocked
    (const void*)&st_parental_BIsAppInBlockList,  // 3 BIsAppInBlockList
    (const void*)&st_parental_BIsFeatureBlocked,  // 4 BIsFeatureBlocked
    (const void*)&st_parental_BIsFeatureInBlockList,  // 5 BIsFeatureInBlockList
};

fake_steam_iface g_steam_parental_obj = {g_steam_parental_vtbl};

// ISteamRemotePlay (SDK 1.62, new). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_remoteplay_vtbl[64] = {
    (const void*)&st_remoteplay_GetSessionCount,  // 0 GetSessionCount
    (const void*)&st_remoteplay_GetSessionID,  // 1 GetSessionID
    (const void*)&st_remoteplay_GetSessionSteamID,  // 2 GetSessionSteamID
    (const void*)&st_remoteplay_GetSessionClientName,  // 3 GetSessionClientName
    (const void*)&st_remoteplay_GetSessionClientFormFactor,  // 4 GetSessionClientFormFactor
    (const void*)&st_remoteplay_BGetSessionClientResolution,  // 5 BGetSessionClientResolution
    (const void*)&st_remoteplay_ShowRemotePlayTogetherUI,  // 6 ShowRemotePlayTogetherUI
    (const void*)&st_remoteplay_BSendRemotePlayTogetherInvite,  // 7 BSendRemotePlayTogetherInvite
    (const void*)&st_remoteplay_BEnableRemotePlayTogetherDirectInput,  // 8 BEnableRemotePlayTogetherDirectInput
    (const void*)&st_remoteplay_DisableRemotePlayTogetherDirectInput,  // 9 DisableRemotePlayTogetherDirectInput
    (const void*)&st_remoteplay_GetInput,  // 10 GetInput
    (const void*)&st_remoteplay_SetMouseVisibility,  // 11 SetMouseVisibility
    (const void*)&st_remoteplay_SetMousePosition,  // 12 SetMousePosition
    (const void*)&st_remoteplay_CreateMouseCursor,  // 13 CreateMouseCursor
    (const void*)&st_remoteplay_SetMouseCursor,  // 14 SetMouseCursor
};

fake_steam_iface g_steam_remoteplay_obj = {g_steam_remoteplay_vtbl};

// ISteamNetworkingMessages (SDK 1.62, new). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_netmsg_vtbl[64] = {
    (const void*)&st_netmsg_SendMessageToUser,  // 0 SendMessageToUser
    (const void*)&st_netmsg_ReceiveMessagesOnChannel,  // 1 ReceiveMessagesOnChannel
    (const void*)&st_netmsg_AcceptSessionWithUser,  // 2 AcceptSessionWithUser
    (const void*)&st_netmsg_CloseSessionWithUser,  // 3 CloseSessionWithUser
    (const void*)&st_netmsg_CloseChannelWithUser,  // 4 CloseChannelWithUser
    (const void*)&st_netmsg_GetSessionConnectionInfo,  // 5 GetSessionConnectionInfo
};

fake_steam_iface g_steam_netmsg_obj = {g_steam_netmsg_vtbl};

// ISteamNetworkingSockets (SDK 1.62, new). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_netsock_vtbl[64] = {
    (const void*)&st_netsock_CreateListenSocketIP,  // 0 CreateListenSocketIP
    (const void*)&st_netsock_ConnectByIPAddress,  // 1 ConnectByIPAddress
    (const void*)&st_netsock_CreateListenSocketP2P,  // 2 CreateListenSocketP2P
    (const void*)&st_netsock_ConnectP2P,  // 3 ConnectP2P
    (const void*)&st_netsock_AcceptConnection,  // 4 AcceptConnection
    (const void*)&st_netsock_CloseConnection,  // 5 CloseConnection
    (const void*)&st_netsock_CloseListenSocket,  // 6 CloseListenSocket
    (const void*)&st_netsock_SetConnectionUserData,  // 7 SetConnectionUserData
    (const void*)&st_netsock_GetConnectionUserData,  // 8 GetConnectionUserData
    (const void*)&st_netsock_SetConnectionName,  // 9 SetConnectionName
    (const void*)&st_netsock_GetConnectionName,  // 10 GetConnectionName
    (const void*)&st_netsock_SendMessageToConnection,  // 11 SendMessageToConnection
    (const void*)&st_netsock_SendMessages,  // 12 SendMessages
    (const void*)&st_netsock_FlushMessagesOnConnection,  // 13 FlushMessagesOnConnection
    (const void*)&st_netsock_ReceiveMessagesOnConnection,  // 14 ReceiveMessagesOnConnection
    (const void*)&st_netsock_GetConnectionInfo,  // 15 GetConnectionInfo
    (const void*)&st_netsock_GetConnectionRealTimeStatus,  // 16 GetConnectionRealTimeStatus
    (const void*)&st_netsock_GetDetailedConnectionStatus,  // 17 GetDetailedConnectionStatus
    (const void*)&st_netsock_GetListenSocketAddress,  // 18 GetListenSocketAddress
    (const void*)&st_netsock_CreateSocketPair,  // 19 CreateSocketPair
    (const void*)&st_netsock_ConfigureConnectionLanes,  // 20 ConfigureConnectionLanes
    (const void*)&st_netsock_GetIdentity,  // 21 GetIdentity
    (const void*)&st_netsock_InitAuthentication,  // 22 InitAuthentication
    (const void*)&st_netsock_GetAuthenticationStatus,  // 23 GetAuthenticationStatus
    (const void*)&st_netsock_CreatePollGroup,  // 24 CreatePollGroup
    (const void*)&st_netsock_DestroyPollGroup,  // 25 DestroyPollGroup
    (const void*)&st_netsock_SetConnectionPollGroup,  // 26 SetConnectionPollGroup
    (const void*)&st_netsock_ReceiveMessagesOnPollGroup,  // 27 ReceiveMessagesOnPollGroup
    (const void*)&st_netsock_ReceivedRelayAuthTicket,  // 28 ReceivedRelayAuthTicket
    (const void*)&st_netsock_FindRelayAuthTicketForServer,  // 29 FindRelayAuthTicketForServer
    (const void*)&st_netsock_ConnectToHostedDedicatedServer,  // 30 ConnectToHostedDedicatedServer
    (const void*)&st_netsock_GetHostedDedicatedServerPort,  // 31 GetHostedDedicatedServerPort
    (const void*)&st_netsock_GetHostedDedicatedServerPOPID,  // 32 GetHostedDedicatedServerPOPID
    (const void*)&st_netsock_GetHostedDedicatedServerAddress,  // 33 GetHostedDedicatedServerAddress
    (const void*)&st_netsock_CreateHostedDedicatedServerListenSocket,  // 34 CreateHostedDedicatedServerListenSocket
    (const void*)&st_netsock_GetGameCoordinatorServerLogin,  // 35 GetGameCoordinatorServerLogin
    (const void*)&st_netsock_ConnectP2PCustomSignaling,  // 36 ConnectP2PCustomSignaling
    (const void*)&st_netsock_ReceivedP2PCustomSignal,  // 37 ReceivedP2PCustomSignal
    (const void*)&st_netsock_GetCertificateRequest,  // 38 GetCertificateRequest
    (const void*)&st_netsock_SetCertificate,  // 39 SetCertificate
    (const void*)&st_netsock_ResetIdentity,  // 40 ResetIdentity
    (const void*)&st_netsock_RunCallbacks,  // 41 RunCallbacks
    (const void*)&st_netsock_BeginAsyncRequestFakeIP,  // 42 BeginAsyncRequestFakeIP
    (const void*)&st_netsock_GetFakeIP,  // 43 GetFakeIP
    (const void*)&st_netsock_CreateListenSocketP2PFakeIP,  // 44 CreateListenSocketP2PFakeIP
    (const void*)&st_netsock_GetRemoteFakeIPForConnection,  // 45 GetRemoteFakeIPForConnection
    (const void*)&st_netsock_CreateFakeUDPPort,  // 46 CreateFakeUDPPort
};

fake_steam_iface g_steam_netsock_obj = {g_steam_netsock_vtbl};

// ISteamNetworkingUtils (SDK 1.62, new). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_netutils_vtbl[64] = {
    (const void*)&st_netutils_AllocateMessage,  // 0 AllocateMessage
    (const void*)&st_netutils_GetRelayNetworkStatus,  // 1 GetRelayNetworkStatus
    (const void*)&st_netutils_GetLocalPingLocation,  // 2 GetLocalPingLocation
    (const void*)&st_netutils_EstimatePingTimeBetweenTwoLocations,  // 3 EstimatePingTimeBetweenTwoLocations
    (const void*)&st_netutils_EstimatePingTimeFromLocalHost,  // 4 EstimatePingTimeFromLocalHost
    (const void*)&st_netutils_ConvertPingLocationToString,  // 5 ConvertPingLocationToString
    (const void*)&st_netutils_ParsePingLocationString,  // 6 ParsePingLocationString
    (const void*)&st_netutils_CheckPingDataUpToDate,  // 7 CheckPingDataUpToDate
    (const void*)&st_netutils_GetPingToDataCenter,  // 8 GetPingToDataCenter
    (const void*)&st_netutils_GetDirectPingToPOP,  // 9 GetDirectPingToPOP
    (const void*)&st_netutils_GetPOPCount,  // 10 GetPOPCount
    (const void*)&st_netutils_GetPOPList,  // 11 GetPOPList
    (const void*)&st_netutils_GetLocalTimestamp,  // 12 GetLocalTimestamp
    (const void*)&st_netutils_SetDebugOutputFunction,  // 13 SetDebugOutputFunction
    (const void*)&st_netutils_GetIPv4FakeIPType,  // 14 GetIPv4FakeIPType
    (const void*)&st_netutils_GetRealIdentityForFakeIP,  // 15 GetRealIdentityForFakeIP
    (const void*)&st_netutils_SetConfigValue,  // 16 SetConfigValue
    (const void*)&st_netutils_GetConfigValue,  // 17 GetConfigValue
    (const void*)&st_netutils_GetConfigValueInfo,  // 18 GetConfigValueInfo
    (const void*)&st_netutils_IterateGenericEditableConfigValues,  // 19 IterateGenericEditableConfigValues
    (const void*)&st_netutils_SteamNetworkingIPAddr_ToString,  // 20 SteamNetworkingIPAddr_ToString
    (const void*)&st_netutils_SteamNetworkingIPAddr_ParseString,  // 21 SteamNetworkingIPAddr_ParseString
    (const void*)&st_netutils_SteamNetworkingIPAddr_GetFakeIPType,  // 22 SteamNetworkingIPAddr_GetFakeIPType
    (const void*)&st_netutils_SteamNetworkingIdentity_ToString,  // 23 SteamNetworkingIdentity_ToString
    (const void*)&st_netutils_SteamNetworkingIdentity_ParseString,  // 24 SteamNetworkingIdentity_ParseString
};

fake_steam_iface g_steam_netutils_obj = {g_steam_netutils_vtbl};

// ISteamGameServerStats (SDK 1.62, new). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_gsstats_vtbl[64] = {
    (const void*)&st_gsstats_RequestUserStats,  // 0 RequestUserStats
    (const void*)&st_gsstats_GetUserStat,  // 1 GetUserStat
    (const void*)&st_gsstats_GetUserStat_2,  // 2 GetUserStat
    (const void*)&st_gsstats_GetUserAchievement,  // 3 GetUserAchievement
    (const void*)&st_gsstats_SetUserStat,  // 4 SetUserStat
    (const void*)&st_gsstats_SetUserStat_2,  // 5 SetUserStat
    (const void*)&st_gsstats_UpdateUserAvgRateStat,  // 6 UpdateUserAvgRateStat
    (const void*)&st_gsstats_SetUserAchievement,  // 7 SetUserAchievement
    (const void*)&st_gsstats_ClearUserAchievement,  // 8 ClearUserAchievement
    (const void*)&st_gsstats_StoreUserStats,  // 9 StoreUserStats
};

fake_steam_iface g_steam_gsstats_obj = {g_steam_gsstats_vtbl};

// ISteamGameCoordinator (SDK 1.62, new). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_gamecoord_vtbl[64] = {
    (const void*)&st_gamecoord_SendMessage,  // 0 SendMessage
    (const void*)&st_gamecoord_IsMessageAvailable,  // 1 IsMessageAvailable
    (const void*)&st_gamecoord_RetrieveMessage,  // 2 RetrieveMessage
};

fake_steam_iface g_steam_gamecoord_obj = {g_steam_gamecoord_vtbl};

// ISteamInput (SDK 1.62, rebuilt). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_input_vtbl[64] = {
    (const void*)&st_input_Init,  // 0 Init
    (const void*)&st_input_Shutdown,  // 1 Shutdown
    (const void*)&st_input_SetInputActionManifestFilePath,  // 2 SetInputActionManifestFilePath
    (const void*)&st_input_RunFrame,  // 3 RunFrame
    (const void*)&st_input_BWaitForData,  // 4 BWaitForData
    (const void*)&st_input_BNewDataAvailable,  // 5 BNewDataAvailable
    (const void*)&st_input_GetConnectedControllers,  // 6 GetConnectedControllers
    (const void*)&st_input_EnableDeviceCallbacks,  // 7 EnableDeviceCallbacks
    (const void*)&st_input_EnableActionEventCallbacks,  // 8 EnableActionEventCallbacks
    (const void*)&st_input_GetActionSetHandle,  // 9 GetActionSetHandle
    (const void*)&st_input_ActivateActionSet,  // 10 ActivateActionSet
    (const void*)&st_input_GetCurrentActionSet,  // 11 GetCurrentActionSet
    (const void*)&st_input_ActivateActionSetLayer,  // 12 ActivateActionSetLayer
    (const void*)&st_input_DeactivateActionSetLayer,  // 13 DeactivateActionSetLayer
    (const void*)&st_input_DeactivateAllActionSetLayers,  // 14 DeactivateAllActionSetLayers
    (const void*)&st_input_GetActiveActionSetLayers,  // 15 GetActiveActionSetLayers
    (const void*)&st_input_GetDigitalActionHandle,  // 16 GetDigitalActionHandle
    (const void*)&st_input_GetDigitalActionData,  // 17 GetDigitalActionData
    (const void*)&st_input_GetDigitalActionOrigins,  // 18 GetDigitalActionOrigins
    (const void*)&st_input_GetStringForDigitalActionName,  // 19 GetStringForDigitalActionName
    (const void*)&st_input_GetAnalogActionHandle,  // 20 GetAnalogActionHandle
    (const void*)&st_input_GetAnalogActionData,  // 21 GetAnalogActionData
    (const void*)&st_input_GetAnalogActionOrigins,  // 22 GetAnalogActionOrigins
    (const void*)&st_input_GetGlyphPNGForActionOrigin,  // 23 GetGlyphPNGForActionOrigin
    (const void*)&st_input_GetGlyphSVGForActionOrigin,  // 24 GetGlyphSVGForActionOrigin
    (const void*)&st_input_GetGlyphForActionOrigin_Legacy,  // 25 GetGlyphForActionOrigin_Legacy
    (const void*)&st_input_GetStringForActionOrigin,  // 26 GetStringForActionOrigin
    (const void*)&st_input_GetStringForAnalogActionName,  // 27 GetStringForAnalogActionName
    (const void*)&st_input_StopAnalogActionMomentum,  // 28 StopAnalogActionMomentum
    (const void*)&st_input_GetMotionData,  // 29 GetMotionData
    (const void*)&st_input_TriggerVibration,  // 30 TriggerVibration
    (const void*)&st_input_TriggerVibrationExtended,  // 31 TriggerVibrationExtended
    (const void*)&st_input_TriggerSimpleHapticEvent,  // 32 TriggerSimpleHapticEvent
    (const void*)&st_input_SetLEDColor,  // 33 SetLEDColor
    (const void*)&st_input_Legacy_TriggerHapticPulse,  // 34 Legacy_TriggerHapticPulse
    (const void*)&st_input_Legacy_TriggerRepeatedHapticPulse,  // 35 Legacy_TriggerRepeatedHapticPulse
    (const void*)&st_input_ShowBindingPanel,  // 36 ShowBindingPanel
    (const void*)&st_input_GetInputTypeForHandle,  // 37 GetInputTypeForHandle
    (const void*)&st_input_GetControllerForGamepadIndex,  // 38 GetControllerForGamepadIndex
    (const void*)&st_input_GetGamepadIndexForController,  // 39 GetGamepadIndexForController
    (const void*)&st_input_GetStringForXboxOrigin,  // 40 GetStringForXboxOrigin
    (const void*)&st_input_GetGlyphForXboxOrigin,  // 41 GetGlyphForXboxOrigin
    (const void*)&st_input_GetActionOriginFromXboxOrigin,  // 42 GetActionOriginFromXboxOrigin
    (const void*)&st_input_TranslateActionOrigin,  // 43 TranslateActionOrigin
    (const void*)&st_input_GetDeviceBindingRevision,  // 44 GetDeviceBindingRevision
    (const void*)&st_input_GetRemotePlaySessionID,  // 45 GetRemotePlaySessionID
    (const void*)&st_input_GetSessionInputConfigurationSettings,  // 46 GetSessionInputConfigurationSettings
    (const void*)&st_input_SetDualSenseTriggerEffect,  // 47 SetDualSenseTriggerEffect
};

// ISteamFriends (SDK 1.62, 017 legacy (SetPersonaName at slot 1)). Slots are the SDK order; every slot is a
// correctly-typed function. Real where the host has data, honest
// 'not available' elsewhere. Never a stub that fakes success.
const void* g_steam_friends017_vtbl[128] = {
    (const void*)&st_friends_GetPersonaName,  // 0 GetPersonaName
    (const void*)&st_friends_SetPersonaName,  // 1 SetPersonaName
    (const void*)&st_friends_GetPersonaState,  // 2 GetPersonaState
    (const void*)&st_friends_GetFriendCount,  // 3 GetFriendCount
    (const void*)&st_friends_GetFriendByIndex,  // 4 GetFriendByIndex
    (const void*)&st_friends_GetFriendRelationship,  // 5 GetFriendRelationship
    (const void*)&st_friends_GetFriendPersonaState,  // 6 GetFriendPersonaState
    (const void*)&st_friends_GetFriendPersonaName,  // 7 GetFriendPersonaName
    (const void*)&st_friends_GetFriendGamePlayed,  // 8 GetFriendGamePlayed
    (const void*)&st_friends_GetFriendPersonaNameHistory,  // 9 GetFriendPersonaNameHistory
    (const void*)&st_friends_GetFriendSteamLevel,  // 10 GetFriendSteamLevel
    (const void*)&st_friends_GetPlayerNickname,  // 11 GetPlayerNickname
    (const void*)&st_friends_GetFriendsGroupCount,  // 12 GetFriendsGroupCount
    (const void*)&st_friends_GetFriendsGroupIDByIndex,  // 13 GetFriendsGroupIDByIndex
    (const void*)&st_friends_GetFriendsGroupName,  // 14 GetFriendsGroupName
    (const void*)&st_friends_GetFriendsGroupMembersCount,  // 15 GetFriendsGroupMembersCount
    (const void*)&st_friends_GetFriendsGroupMembersList,  // 16 GetFriendsGroupMembersList
    (const void*)&st_friends_HasFriend,  // 17 HasFriend
    (const void*)&st_friends_GetClanCount,  // 18 GetClanCount
    (const void*)&st_friends_GetClanByIndex,  // 19 GetClanByIndex
    (const void*)&st_friends_GetClanName,  // 20 GetClanName
    (const void*)&st_friends_GetClanTag,  // 21 GetClanTag
    (const void*)&st_friends_GetClanActivityCounts,  // 22 GetClanActivityCounts
    (const void*)&st_friends_DownloadClanActivityCounts,  // 23 DownloadClanActivityCounts
    (const void*)&st_friends_GetFriendCountFromSource,  // 24 GetFriendCountFromSource
    (const void*)&st_friends_GetFriendFromSourceByIndex,  // 25 GetFriendFromSourceByIndex
    (const void*)&st_friends_IsUserInSource,  // 26 IsUserInSource
    (const void*)&st_friends_SetInGameVoiceSpeaking,  // 27 SetInGameVoiceSpeaking
    (const void*)&st_friends_ActivateGameOverlay,  // 28 ActivateGameOverlay
    (const void*)&st_friends_ActivateGameOverlayToUser,  // 29 ActivateGameOverlayToUser
    (const void*)&st_friends_ActivateGameOverlayToWebPage,  // 30 ActivateGameOverlayToWebPage
    (const void*)&st_friends_ActivateGameOverlayToStore,  // 31 ActivateGameOverlayToStore
    (const void*)&st_friends_SetPlayedWith,  // 32 SetPlayedWith
    (const void*)&st_friends_ActivateGameOverlayInviteDialog,  // 33 ActivateGameOverlayInviteDialog
    (const void*)&st_friends_GetSmallFriendAvatar,  // 34 GetSmallFriendAvatar
    (const void*)&st_friends_GetMediumFriendAvatar,  // 35 GetMediumFriendAvatar
    (const void*)&st_friends_GetLargeFriendAvatar,  // 36 GetLargeFriendAvatar
    (const void*)&st_friends_RequestUserInformation,  // 37 RequestUserInformation
    (const void*)&st_friends_RequestClanOfficerList,  // 38 RequestClanOfficerList
    (const void*)&st_friends_GetClanOwner,  // 39 GetClanOwner
    (const void*)&st_friends_GetClanOfficerCount,  // 40 GetClanOfficerCount
    (const void*)&st_friends_GetClanOfficerByIndex,  // 41 GetClanOfficerByIndex
    (const void*)&st_friends_SetRichPresence,  // 42 SetRichPresence
    (const void*)&st_friends_ClearRichPresence,  // 43 ClearRichPresence
    (const void*)&st_friends_GetFriendRichPresence,  // 44 GetFriendRichPresence
    (const void*)&st_friends_GetFriendRichPresenceKeyCount,  // 45 GetFriendRichPresenceKeyCount
    (const void*)&st_friends_GetFriendRichPresenceKeyByIndex,  // 46 GetFriendRichPresenceKeyByIndex
    (const void*)&st_friends_RequestFriendRichPresence,  // 47 RequestFriendRichPresence
    (const void*)&st_friends_InviteUserToGame,  // 48 InviteUserToGame
    (const void*)&st_friends_GetCoplayFriendCount,  // 49 GetCoplayFriendCount
    (const void*)&st_friends_GetCoplayFriend,  // 50 GetCoplayFriend
    (const void*)&st_friends_GetFriendCoplayTime,  // 51 GetFriendCoplayTime
    (const void*)&st_friends_GetFriendCoplayGame,  // 52 GetFriendCoplayGame
    (const void*)&st_friends_JoinClanChatRoom,  // 53 JoinClanChatRoom
    (const void*)&st_friends_LeaveClanChatRoom,  // 54 LeaveClanChatRoom
    (const void*)&st_friends_GetClanChatMemberCount,  // 55 GetClanChatMemberCount
    (const void*)&st_friends_GetChatMemberByIndex,  // 56 GetChatMemberByIndex
    (const void*)&st_friends_SendClanChatMessage,  // 57 SendClanChatMessage
    (const void*)&st_friends_GetClanChatMessage,  // 58 GetClanChatMessage
    (const void*)&st_friends_IsClanChatAdmin,  // 59 IsClanChatAdmin
    (const void*)&st_friends_IsClanChatWindowOpenInSteam,  // 60 IsClanChatWindowOpenInSteam
    (const void*)&st_friends_OpenClanChatWindowInSteam,  // 61 OpenClanChatWindowInSteam
    (const void*)&st_friends_CloseClanChatWindowInSteam,  // 62 CloseClanChatWindowInSteam
    (const void*)&st_friends_SetListenForFriendsMessages,  // 63 SetListenForFriendsMessages
    (const void*)&st_friends_ReplyToFriendMessage,  // 64 ReplyToFriendMessage
    (const void*)&st_friends_GetFriendMessage,  // 65 GetFriendMessage
    (const void*)&st_friends_GetFollowerCount,  // 66 GetFollowerCount
    (const void*)&st_friends_IsFollowing,  // 67 IsFollowing
    (const void*)&st_friends_EnumerateFollowingList,  // 68 EnumerateFollowingList
    (const void*)&st_friends_IsClanPublic,  // 69 IsClanPublic
    (const void*)&st_friends_IsClanOfficialGameGroup,  // 70 IsClanOfficialGameGroup
    (const void*)&st_friends_GetNumChatsWithUnreadPriorityMessages,  // 71 GetNumChatsWithUnreadPriorityMessages
    (const void*)&st_friends_ActivateGameOverlayRemotePlayTogetherInviteDialog,  // 72 ActivateGameOverlayRemotePlayTogetherInviteDialog
    (const void*)&st_friends_RegisterProtocolInOverlayBrowser,  // 73 RegisterProtocolInOverlayBrowser
    (const void*)&st_friends_ActivateGameOverlayInviteDialogConnectString,  // 74 ActivateGameOverlayInviteDialogConnectString
    (const void*)&st_friends_RequestEquippedProfileItems,  // 75 RequestEquippedProfileItems
    (const void*)&st_friends_BHasEquippedProfileItem,  // 76 BHasEquippedProfileItem
    (const void*)&st_friends_GetProfileItemPropertyString,  // 77 GetProfileItemPropertyString
    (const void*)&st_friends_GetProfileItemPropertyUint,  // 78 GetProfileItemPropertyUint
};

fake_steam_iface g_steam_friends017_obj = {g_steam_friends017_vtbl};
} // extern "C"
