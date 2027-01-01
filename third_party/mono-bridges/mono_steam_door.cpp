// tiramisu/third_party/mono-bridges/mono_steam_door.cpp
// SysV front door for Steamworks.NET CSteamworks P/Invokes from managed
// code (Celeste under embedded Mono + FNA). One .so serves both the
// "CSteamworks" and "sdkencryptedappticket" dllmaps.
//
// Every real function forwards to src/trt/bridge_steam.cpp — the same
// Steam client the 64-bit native bridge uses. One Steam client, two
// front doors. The bridge's st_* vtable functions are TRT_GUEST_ABI
// (ms_abi on Linux); these wrappers are plain SysV and the compiler
// handles the ABI transition at the call.
//
// Two marshaling traps, handled here:
//  * ISteamClient_GetISteam* takes (user, pipe, version) in the managed
//    API but the bridge takes (self, pipe, user, version) — the door
//    swaps user/pipe. (GetISteamUtils has no user param at all.)
//  * ISteamUser_GetSteamID returns a plain u64 in RAX (the managed
//    signature), so the door calls st_user_GetSteamID(self, &tmp) and
//    returns tmp — NOT through the vtable (the bridge's vtable call
//    would expect the MS-ABI hidden-sret convention).
//
// Functions the bridge does NOT implement get a fail-visible function
// from gen/gen_steam_failvisible.inc (loud log + safe failure value),
// never a silent stub that pretends success. Notably
// ISteamUserStats_* route to the bridge's local stats backend
// (RequestCurrentStats queues UserStatsReceived 1101).
//
// Marker exports (the harness asserts these exist to prove the REAL .so
// is loaded — the old stubs export neither):
//   trt_mono_bridge_is_real() -> 1
//   trt_mono_bridge_name() -> "steam-real"
#include <cstdio>
#include <cstdint>
#include "../../src/trt/thunk.h"
#include <cstdlib>
#include <cstring>
#include <atomic>

#include "../../src/trt/bridge_steam.h"
#include "../../src/trt/trt.h"

#if defined(_WIN32)
#define MONO_DOOR_EXPORT __declspec(dllexport)
#else
#define MONO_DOOR_EXPORT
#endif

// ---- hang diagnostics (0.2.99): rate-limited counters on the callback /
// input-frame paths. Terraria hangs after ISteamInput_Init with no further
// logged door call; these counters prove whether it is spinning in
// RunCallbacks/ManualDispatch/BWaitForData or stuck in managed/FNA code
// (no counter lines at all). Log first 3, then every 600th.
namespace {
std::atomic<unsigned long long> g_run_cb{0}, g_md_frame{0}, g_md_next{0},
    g_md_free{0}, g_api_result{0}, g_api_done{0}, g_input_frame{0},
    g_input_wait{0}, g_input_new{0}, g_input_ctrl{0};
void door_tick(std::atomic<unsigned long long>& c, const char* name,
               long long extra) {
  unsigned long long n = c.fetch_add(1) + 1;
  if (n <= 3 || (n % 600) == 0) {
    char line[192];
    std::snprintf(line, sizeof(line), "steam-door: %s count=%llu extra=%lld",
                  name, n, extra);
    trt_core_log(line);
  }
}
}  // namespace

extern "C" {

// ---- markers: prove the real bridge is loaded ----
int trt_mono_bridge_is_real(void) { return 1; }
const char* trt_mono_bridge_name(void) { return "steam-real"; }

// ---- helpers ----
void* steam_client(void) { return &g_steam_client_obj; }
void* steam_user(void) { return &g_steam_user_obj; }
void* steam_apps(void) { return &g_steam_apps_obj; }
void* steam_utils(void) { return &g_steam_utils_obj; }
void* steam_friends(void) { return &g_steam_friends_obj; }
void* steam_userstats(void) { return &g_steam_userstats_obj; }
void* steam_rs(void) { return &g_steam_rs_obj; }
void* steam_input(void) { return &g_steam_input_obj; }

// Read steam_appid.txt the way the real Steam client does: from the game
// dir (mono_host sets TIRAMISU_GAME_DIR) or the current directory. The
// game ALSO sets the AppID itself via RestartAppIfNecessary(appid), so
// a missing file is not fatal — the bridge default (0) stands until the
// game calls RestartAppIfNecessary.
void steam_read_appid_file(void) {
  char path[1024];
  const char* dir = getenv("TIRAMISU_GAME_DIR");
  FILE* f = nullptr;
  if (dir && dir[0]) {
    snprintf(path, sizeof(path), "%s/steam_appid.txt", dir);
    f = fopen(path, "r");
  }
  if (!f) f = fopen("steam_appid.txt", "r");
  if (!f) return;
  unsigned int appid = 0;
  if (fscanf(f, "%u", &appid) == 1 && appid != 0)
    trt_steam_set_appid(appid);
  fclose(f);
}

// ---- flat SteamAPI functions ----
int Init(void) {
  trt_core_log("steam-door: Init called");
  steam_read_appid_file();
  const int r = trt_SteamAPI_Init();
  char line[96];
  std::snprintf(line, sizeof(line), "steam-door: Init -> %d", r);
  trt_core_log(line);
  return r;
}
void Shutdown(void) { trt_SteamAPI_Shutdown(); }
int RestartAppIfNecessary(unsigned int appid) {
  trt_core_log("steam-door: RestartAppIfNecessary called");
  return trt_SteamAPI_RestartAppIfNecessary(appid);
}
void RunCallbacks(void) { door_tick(g_run_cb, "RunCallbacks", 0); trt_SteamAPI_RunCallbacks(); }
int SteamInternal_SteamAPI_Init(const char* ver, char* out_err) {
  (void)ver;
  trt_core_log("steam-door: SteamInternal_SteamAPI_Init called");
  steam_read_appid_file();
  const int r = trt_SteamAPI_Init();
  if (out_err) out_err[0] = 0;
  char line[256];
  std::snprintf(line, sizeof(line),
                "steam-door: SteamInternal_SteamAPI_Init ver=%.80s -> %d",
                ver ? ver : "(null)", r ? 0 : 1);
  trt_core_log(line);
  return r ? 0 : 1;  // k_ESteamAPIInitResult_OK / FailedGeneric
}
int IsSteamRunning(void) {
  trt_core_log("steam-door: IsSteamRunning called");
  return trt_SteamAPI_IsSteamRunning();
}
void Steam_RunCallbacks_(int pipe, int game_server) {
  (void)game_server;  // one dispatch queue in the bridge
  door_tick(g_md_frame, "ManualDispatch_RunFrame", pipe);
  trt_SteamAPI_ManualDispatch_RunFrame(pipe);
}
int Steam_GetHSteamUserCurrent_(void) {
  return trt_SteamAPI_GetHSteamUser();
}
int GetHSteamPipe_(void) { return trt_SteamAPI_GetHSteamPipe(); }
int GetHSteamUser_(void) { return trt_SteamAPI_GetHSteamUser(); }
void GameServer_RunCallbacks(void) { door_tick(g_run_cb, "GameServer_RunCallbacks", 0); trt_SteamAPI_RunCallbacks(); }
void* SteamClient_(void) { return steam_client(); }
void SteamAPI_ManualDispatch_Init(void) { trt_core_log("steam-door: ManualDispatch_Init"); trt_SteamAPI_ManualDispatch_Init(); }
void SteamAPI_ManualDispatch_RunFrame(int pipe) { door_tick(g_md_frame, "ManualDispatch_RunFrame", pipe); trt_SteamAPI_ManualDispatch_RunFrame(pipe); }
int SteamAPI_ManualDispatch_GetNextCallback(int pipe, void* msg) { int r = trt_SteamAPI_ManualDispatch_GetNextCallback(pipe, msg); door_tick(g_md_next, "ManualDispatch_GetNextCallback", r); if (r && msg) { char l[128]; std::snprintf(l,sizeof(l),"steam-door: delivered callback id=%d size=%d", *(int*)((char*)msg+4), *(int*)((char*)msg+16)); trt_core_log(l); } return r; }
void SteamAPI_ManualDispatch_FreeLastCallback(int pipe) { door_tick(g_md_free, "ManualDispatch_FreeLastCallback", pipe); trt_SteamAPI_ManualDispatch_FreeLastCallback(pipe); }
int SteamAPI_ManualDispatch_GetAPICallResult(int pipe, unsigned long long call, void* buf, int buf_sz, int expected_cb, int* failed) {
  (void)pipe;
  int r = trt_SteamAPI_GetAPICallResult(call, buf, buf_sz, expected_cb, failed);
  door_tick(g_api_result, "ManualDispatch_GetAPICallResult", expected_cb);
  return r;
}
void SteamAPI_RegisterCallback(void* cb, int callback_id);
void SteamAPI_UnregisterCallback(void* cb);
void SteamAPI_RegisterCallResult(void* cb, unsigned long long call_id) { char l[128]; std::snprintf(l,sizeof(l),"steam-door: RegisterCallResult call=%llu", call_id); trt_core_log(l); trt_SteamAPI_RegisterCallResult(cb, call_id); }
void SteamAPI_UnregisterCallResult(void* cb, unsigned long long call_id) { trt_SteamAPI_UnregisterCallResult(cb, call_id); }
int SteamAPI_IsAPICallCompleted(unsigned long long handle, int* failed) { int r = trt_SteamAPI_IsAPICallCompleted(handle, failed); door_tick(g_api_done, "IsAPICallCompleted", r); return r; }
int SteamAPI_GetAPICallResult(unsigned long long handle, void* buf, int buf_sz, int expected_cb, int* failed) { int r = trt_SteamAPI_GetAPICallResult(handle, buf, buf_sz, expected_cb, failed); door_tick(g_api_result, "GetAPICallResult", expected_cb); return r; }
int SteamAPI_GetAPICallFailureReason(unsigned long long handle) { return trt_SteamAPI_GetAPICallFailureReason(handle); }
void* SteamInternal_FindOrCreateUserInterface(int user, const char* ver) {
  void* r = trt_SteamInternal_FindOrCreateUserInterface(user, ver);
  char l[160]; std::snprintf(l,sizeof(l),"steam-door: FindOrCreateUserInterface ver=%.60s -> %s", ver ? ver : "(null)", r ? "ok" : "NULL"); trt_core_log(l);
  return r ? r : steam_client();
}
void* SteamInternal_FindOrCreateGameServerInterface(int user, const char* ver) {
  void* r = trt_SteamInternal_FindOrCreateGameServerInterface(user, ver);
  char l[160]; std::snprintf(l,sizeof(l),"steam-door: FindOrCreateGameServerInterface ver=%.60s -> %s", ver ? ver : "(null)", r ? "ok" : "NULL"); trt_core_log(l);
  return r ? r : steam_client();
}
void* SteamInternal_CreateInterface_(const char* ver) {
  void* r = trt_SteamInternal_CreateInterface(ver);
  char l[160]; std::snprintf(l,sizeof(l),"steam-door: CreateInterface ver=%.60s -> %s", ver ? ver : "(null)", r ? "ok" : "NULL"); trt_core_log(l);
  return r ? r : steam_client();
}

// ---- ISteamApps ----
int ISteamApps_BIsSubscribed(void) { int r = st_apps_BIsSubscribed(steam_apps()); trt_core_log(r ? "steam-door: BIsSubscribed -> 1" : "steam-door: BIsSubscribed -> 0"); return r; }
int ISteamApps_BIsLowViolence(void) {
  return st_apps_BIsLowViolence(steam_apps());
}
int ISteamApps_BIsCybercafe(void) {
  return st_apps_BIsCybercafe(steam_apps());
}
int ISteamApps_BIsVACBanned(void) {
  return st_apps_BIsVACBanned(steam_apps());
}
const char* ISteamApps_GetCurrentGameLanguage(void) {
  return st_apps_GetLang(steam_apps());
}
const char* ISteamApps_GetAvailableGameLanguages(void) {
  return st_apps_GetAvailLangs(steam_apps());
}
int ISteamApps_BIsSubscribedApp(unsigned int appid) { int r = st_apps_BIsSubscribedApp(steam_apps(), appid); char l[96]; std::snprintf(l,sizeof(l),"steam-door: BIsSubscribedApp(%u) -> %d",appid,r); trt_core_log(l); return r; }
int ISteamApps_BIsDlcInstalled(unsigned int appid) {
  return st_apps_BIsDlcInstalled(steam_apps(), appid);
}
int ISteamApps_GetCurrentBetaName(char* buf, int size) {
  return st_apps_GetCurrentBetaName(steam_apps(), buf, size);
}
unsigned int ISteamApps_GetAppInstallDir(unsigned int appid, char* folder,
                                         unsigned int cap) {
  return st_apps_GetAppInstallDir(steam_apps(), appid, folder, cap);
}
const char* ISteamApps_GetLaunchQueryParam(const char* key) {
  return st_apps_GetLaunchQueryParam(steam_apps(), key);
}
int ISteamApps_GetAppBuildId(void) {
  return st_apps_GetAppBuildId(steam_apps());
}

// ---- ISteamClient ----
// Managed (user, pipe, version) -> bridge (self, pipe, user, version).
int ISteamClient_CreateSteamPipe(void) {
  return st_client_CreateSteamPipe(steam_client());
}
int ISteamClient_BReleaseSteamPipe(int pipe) {
  return st_client_BReleaseSteamPipe(steam_client(), pipe);
}
int ISteamClient_ConnectToGlobalUser(int pipe) {
  return st_client_ConnectToGlobalUser(steam_client(), pipe);
}
int ISteamClient_CreateLocalUser(int* pipe, int acct) {
  return st_client_CreateLocalUser(steam_client(), pipe, acct);
}
void ISteamClient_ReleaseUser(int pipe, int user) {
  st_client_ReleaseUser(steam_client(), pipe, user);
}
void* ISteamClient_GetISteamUser(int user, int pipe, const char* version) {
  void* r = st_client_GetISteamUser(steam_client(), pipe, user, version);
  char l[160]; std::snprintf(l,sizeof(l),"steam-door: GetISteamUser -> %s", r ? "ok" : "NULL"); trt_core_log(l);
  return r;
}
void* ISteamClient_GetISteamGameServer(int user, int pipe,
                                       const char* version) {
  void* r = st_client_GetISteamGameServer(steam_client(), pipe, user, version);
  char l[160]; std::snprintf(l,sizeof(l),"steam-door: GetISteamGameServer -> %s", r ? "ok" : "NULL"); trt_core_log(l);
  return r;
}
void ISteamClient_SetLocalIPBinding(unsigned int addr, unsigned short port) {
  // The bridge takes a pointer to the address; the managed API passes
  // it by value.
  u32 a = addr;
  st_client_SetLocalIPBinding(steam_client(), &a, port);
}
void* ISteamClient_GetISteamFriends(int user, int pipe, const char* version) {
  void* r = st_client_GetISteamFriends(steam_client(), pipe, user, version);
  char l[160]; std::snprintf(l,sizeof(l),"steam-door: GetISteamFriends -> %s", r ? "ok" : "NULL"); trt_core_log(l);
  return r;
}
void* ISteamClient_GetISteamUtils(int pipe, const char* version) {
  void* r = st_client_GetISteamUtils(steam_client(), pipe, version);
  char l[160]; std::snprintf(l,sizeof(l),"steam-door: GetISteamUtils -> %s", r ? "ok" : "NULL"); trt_core_log(l);
  return r;
}
void* ISteamClient_GetISteamMatchmaking(int user, int pipe,
                                        const char* version) {
  void* r = st_client_GetISteamMatchmaking(steam_client(), pipe, user, version);
  char l[160]; std::snprintf(l,sizeof(l),"steam-door: GetISteamMatchmaking -> %s", r ? "ok" : "NULL"); trt_core_log(l);
  return r;
}
void* ISteamClient_GetISteamMatchmakingServers(int user, int pipe,
                                               const char* version) {
  void* r = st_client_GetISteamMatchmakingServers(steam_client(), pipe, user,
                                               version);
  char l[160]; std::snprintf(l,sizeof(l),"steam-door: GetISteamMatchmakingServers -> %s", r ? "ok" : "NULL"); trt_core_log(l);
  return r;
}
void* ISteamClient_GetISteamGenericInterface(int user, int pipe,
                                             const char* version) {
  void* r = st_client_GetISteamGenericInterface(steam_client(), pipe, user,
                                             version);
  char l[160]; std::snprintf(l,sizeof(l),"steam-door: GetISteamGenericInterface -> %s", r ? "ok" : "NULL"); trt_core_log(l);
  return r;
}
void* ISteamClient_GetISteamUserStats(int user, int pipe,
                                      const char* version) {
  void* r = st_client_GetISteamUserStats(steam_client(), pipe, user, version);
  char l[160]; std::snprintf(l,sizeof(l),"steam-door: GetISteamUserStats -> %s", r ? "ok" : "NULL"); trt_core_log(l);
  return r;
}
void* ISteamClient_GetISteamGameServerStats(int user, int pipe,
                                            const char* version) {
  void* r = st_client_GetISteamGameServerStats(steam_client(), pipe, user,
                                            version);
  char l[160]; std::snprintf(l,sizeof(l),"steam-door: GetISteamGameServerStats -> %s", r ? "ok" : "NULL"); trt_core_log(l);
  return r;
}
void* ISteamClient_GetISteamApps(int user, int pipe, const char* version) {
  void* r = st_client_GetISteamApps(steam_client(), pipe, user, version);
  char l[160]; std::snprintf(l,sizeof(l),"steam-door: GetISteamApps -> %s", r ? "ok" : "NULL"); trt_core_log(l);
  return r;
}
void* ISteamClient_GetISteamNetworking(int user, int pipe,
                                       const char* version) {
  void* r = st_client_GetISteamNetworking(steam_client(), pipe, user, version);
  char l[160]; std::snprintf(l,sizeof(l),"steam-door: GetISteamNetworking -> %s", r ? "ok" : "NULL"); trt_core_log(l);
  return r;
}
void* ISteamClient_GetISteamRemoteStorage(int user, int pipe,
                                          const char* version) {
  void* r = st_client_GetISteamRemoteStorage(steam_client(), pipe, user,
                                          version);
  char l[160]; std::snprintf(l,sizeof(l),"steam-door: GetISteamRemoteStorage -> %s", r ? "ok" : "NULL"); trt_core_log(l);
  return r;
}
void* ISteamClient_GetISteamScreenshots(int user, int pipe,
                                        const char* version) {
  void* r = st_client_GetISteamScreenshots(steam_client(), pipe, user, version);
  char l[160]; std::snprintf(l,sizeof(l),"steam-door: GetISteamScreenshots -> %s", r ? "ok" : "NULL"); trt_core_log(l);
  return r;
}
unsigned int ISteamClient_GetIPCCallCount(void) {
  return st_client_GetIPCCallCount(steam_client());
}
void ISteamClient_SetWarningMessageHook(void* hook) {
  st_client_SetWarningMessageHook(steam_client(), hook);
}
int ISteamClient_BShutdownIfAllPipesClosed(void) {
  return st_client_BShutdownIfAllPipesClosed(steam_client());
}
void* ISteamClient_GetISteamHTTP(int user, int pipe, const char* version) {
  void* r = st_client_GetISteamHTTP(steam_client(), pipe, user, version);
  char l[160]; std::snprintf(l,sizeof(l),"steam-door: GetISteamHTTP -> %s", r ? "ok" : "NULL"); trt_core_log(l);
  return r;
}
void* ISteamClient_GetISteamUnifiedMessages(int user, int pipe,
                                            const char* version) {
  void* r = st_client_GetISteamUnifiedMessages(steam_client(), pipe, user,
                                            version);
  char l[160]; std::snprintf(l,sizeof(l),"steam-door: GetISteamUnifiedMessages -> %s", r ? "ok" : "NULL"); trt_core_log(l);
  return r;
}
void* ISteamClient_GetISteamController(int user, int pipe,
                                       const char* version) {
  void* r = st_client_GetISteamController(steam_client(), pipe, user, version);
  char l[160]; std::snprintf(l,sizeof(l),"steam-door: GetISteamController -> %s", r ? "ok" : "NULL"); trt_core_log(l);
  return r;
}
void* ISteamClient_GetISteamUGC(int user, int pipe, const char* version) {
  void* r = st_client_GetISteamUGC(steam_client(), pipe, user, version);
  char l[160]; std::snprintf(l,sizeof(l),"steam-door: GetISteamUGC -> %s", r ? "ok" : "NULL"); trt_core_log(l);
  return r;
}
void* ISteamClient_GetISteamAppList(int user, int pipe, const char* version) {
  void* r = st_client_GetISteamAppList(steam_client(), pipe, user, version);
  char l[160]; std::snprintf(l,sizeof(l),"steam-door: GetISteamAppList -> %s", r ? "ok" : "NULL"); trt_core_log(l);
  return r;
}
void* ISteamClient_GetISteamMusic(int user, int pipe, const char* version) {
  void* r = st_client_GetISteamMusic(steam_client(), pipe, user, version);
  char l[160]; std::snprintf(l,sizeof(l),"steam-door: GetISteamMusic -> %s", r ? "ok" : "NULL"); trt_core_log(l);
  return r;
}

// Newer Steamworks.NET interface getters: no bridge backend for these
// interfaces; return the client object as a non-null placeholder so
// CSteamAPIContext.Init completes (method calls fail visibly by name).
void* ISteamClient_GetISteamGameSearch(int user, int pipe, const char* version) { (void)user; (void)pipe; (void)version; trt_core_log("steam-door: GetISteamGameSearch placeholder"); return steam_client(); }
void* ISteamClient_GetISteamParties(int user, int pipe, const char* version) { (void)user; (void)pipe; (void)version; trt_core_log("steam-door: GetISteamParties placeholder"); return steam_client(); }
void* ISteamClient_GetISteamRemotePlay(int user, int pipe, const char* version) { (void)user; (void)pipe; (void)version; trt_core_log("steam-door: GetISteamRemotePlay placeholder"); return steam_client(); }
void* ISteamClient_GetISteamTimeline(int user, int pipe, const char* version) { (void)user; (void)pipe; (void)version; trt_core_log("steam-door: GetISteamTimeline placeholder"); return steam_client(); }
void* ISteamClient_GetISteamInput(int user, int pipe, const char* version) { (void)user; (void)pipe; (void)version; trt_core_log("steam-door: GetISteamInput placeholder"); return steam_client(); }
void* ISteamClient_GetISteamParentalSettings(int user, int pipe, const char* version) { (void)user; (void)pipe; (void)version; trt_core_log("steam-door: GetISteamParentalSettings placeholder"); return steam_client(); }
void* ISteamClient_GetISteamNetworkingMessages(int user, int pipe, const char* version) { (void)user; (void)pipe; (void)version; trt_core_log("steam-door: GetISteamNetworkingMessages placeholder"); return steam_client(); }
void* ISteamClient_GetISteamNetworkingSockets(int user, int pipe, const char* version) { (void)user; (void)pipe; (void)version; trt_core_log("steam-door: GetISteamNetworkingSockets placeholder"); return steam_client(); }
void* ISteamClient_GetISteamNetworkingUtils(int user, int pipe, const char* version) { (void)user; (void)pipe; (void)version; trt_core_log("steam-door: GetISteamNetworkingUtils placeholder"); return steam_client(); }
void* ISteamClient_GetISteamGameCoordinator(int user, int pipe, const char* version) { (void)user; (void)pipe; (void)version; trt_core_log("steam-door: GetISteamGameCoordinator placeholder"); return steam_client(); }
// ---- ISteamInput (new Steamworks.NET names; self dropped by wrapper) ----
int ISteamInput_Init(int explicitly) {
  int r = st_input_Init(steam_input(), explicitly);
  trt_core_log(r ? "steam-door: ISteamInput_Init -> 1" : "steam-door: ISteamInput_Init -> 0");
  return r;
}
int ISteamInput_Shutdown(void) { return st_input_Shutdown(steam_input()); }
void ISteamInput_RunFrame(int reserved) { door_tick(g_input_frame, "ISteamInput_RunFrame", reserved); st_input_RunFrame(steam_input(), reserved); }
int ISteamInput_GetConnectedControllers(u64* handles) { int r = st_input_GetConnectedControllers(steam_input(), handles); door_tick(g_input_ctrl, "ISteamInput_GetConnectedControllers", r); return r; }
u64 ISteamInput_GetControllerForGamepadIndex(int index) { return st_input_GetControllerForGamepadIndex(steam_input(), index); }
int ISteamInput_GetGamepadIndexForController(u64 handle) { return st_input_GetGamepadIndexForController(steam_input(), handle); }
int ISteamInput_GetInputTypeForHandle(u64 handle) { return st_input_GetInputTypeForHandle(steam_input(), handle); }
void ISteamInput_TriggerVibration(u64 handle, unsigned short left, unsigned short right) { st_input_TriggerVibration(steam_input(), handle, left, right); }
void ISteamInput_TriggerVibrationExtended(u64 handle, unsigned short left, unsigned short right, unsigned short lt, unsigned short rt) { st_input_TriggerVibrationExtended(steam_input(), handle, left, right, lt, rt); }
const char* ISteamInput_GetStringForDigitalActionName(u64 action) { return st_input_GetStringForDigitalActionName(steam_input(), action); }
const char* ISteamInput_GetStringForAnalogActionName(u64 action) { return st_input_GetStringForAnalogActionName(steam_input(), action); }
int ISteamInput_BWaitForData(int wait_forever, unsigned int timeout) { int r = st_input_BWaitForData(steam_input(), wait_forever, timeout); door_tick(g_input_wait, "ISteamInput_BWaitForData", r); return r; }
int ISteamInput_BNewDataAvailable(void) { int r = st_input_BNewDataAvailable(steam_input()); door_tick(g_input_new, "ISteamInput_BNewDataAvailable", r); return r; }
u64 ISteamInput_GetActionSetHandle(const char* name) { char l[160]; std::snprintf(l,sizeof(l),"steam-door: GetActionSetHandle name=%.80s", name ? name : "(null)"); trt_core_log(l); return 0; }
void ISteamInput_ActivateActionSet(u64 handle, u64 set) { (void)handle; (void)set; }
u64 ISteamInput_GetCurrentActionSet(u64 handle) { (void)handle; return 0; }
void ISteamInput_ActivateActionSetLayer(u64 handle, u64 layer) { (void)handle; (void)layer; }
void ISteamInput_DeactivateActionSetLayer(u64 handle, u64 layer) { (void)handle; (void)layer; }
void ISteamInput_DeactivateAllActionSetLayers(u64 handle) { (void)handle; }
int ISteamInput_GetActiveActionSetLayers(u64 handle, u64* layers) { (void)handle; (void)layers; return 0; }
u64 ISteamInput_GetDigitalActionHandle(const char* name) { char l[160]; std::snprintf(l,sizeof(l),"steam-door: GetDigitalActionHandle name=%.80s", name ? name : "(null)"); trt_core_log(l); return 0; }
u64 ISteamInput_GetAnalogActionHandle(const char* name) { char l[160]; std::snprintf(l,sizeof(l),"steam-door: GetAnalogActionHandle name=%.80s", name ? name : "(null)"); trt_core_log(l); return 0; }
void ISteamInput_StopAnalogActionMomentum(u64 handle, u64 action) { (void)handle; (void)action; }
int ISteamInput_GetMotionData(u64 handle, void* data) { (void)handle; if (data) memset(data, 0, 40); return 0; }
void ISteamInput_TriggerHapticPulse(u64 handle, int pad, unsigned short duration) { (void)handle; (void)pad; (void)duration; }
void ISteamInput_TriggerRepeatedHapticPulse(u64 handle, int pad, unsigned short duration, unsigned short off, unsigned short repeat, unsigned int flags) { (void)handle; (void)pad; (void)duration; (void)off; (void)repeat; (void)flags; }
void ISteamInput_TriggerSimpleHapticEvent(u64 handle, int type, unsigned char intensity, char gain, unsigned char other_intensity, char other_gain) { (void)handle; (void)type; (void)intensity; (void)gain; (void)other_intensity; (void)other_gain; }
void ISteamInput_SetLEDColor(u64 handle, unsigned char r, unsigned char g, unsigned char b, unsigned int flags) { (void)handle; (void)r; (void)g; (void)b; (void)flags; }
void ISteamInput_Legacy_TriggerHapticPulse(u64 handle, int pad, unsigned short duration) { (void)handle; (void)pad; (void)duration; }
void ISteamInput_Legacy_TriggerRepeatedHapticPulse(u64 handle, int pad, unsigned short duration, unsigned short off, unsigned short repeat, unsigned int flags) { (void)handle; (void)pad; (void)duration; (void)off; (void)repeat; (void)flags; }
int ISteamInput_ShowBindingPanel(u64 handle) { (void)handle; return 0; }
const char* ISteamInput_GetStringForXboxOrigin(int origin) { (void)origin; return ""; }
const char* ISteamInput_GetStringForActionOrigin(u64 handle, u64 set, u64 action) { (void)handle; (void)set; (void)action; return ""; }
int ISteamInput_TranslateActionOrigin(int input_type, int origin) { (void)input_type; return origin; }
int ISteamInput_GetDeviceBindingRevision(u64 handle, int* major, int* minor) { (void)handle; if (major) *major = 0; if (minor) *minor = 0; return 0; }
unsigned int ISteamInput_GetRemotePlaySessionID(u64 handle) { (void)handle; return 0; }
unsigned short ISteamInput_GetSessionInputConfigurationSettings(void) { return 0; }
void ISteamInput_SetDualSenseTriggerEffect(u64 handle, void* param) { (void)handle; (void)param; }
int ISteamInput_SetInputActionManifestFilePath(const char* path) { char l[256]; std::snprintf(l,sizeof(l),"steam-door: SetInputActionManifestFilePath path=%.160s", path ? path : "(null)"); trt_core_log(l); return 1; }
void ISteamInput_GetDigitalActionData(u64 handle, u64 action, void* data) { (void)handle; (void)action; if (data) memset(data, 0, 8); }
void ISteamInput_GetAnalogActionData(u64 handle, u64 action, void* data) { (void)handle; (void)action; if (data) memset(data, 0, 16); }
int ISteamInput_GetActionOriginFromXboxOrigin(int input_type, int origin) { (void)input_type; return origin; }
const char* ISteamInput_GetGlyphPNGForActionOrigin(int origin, int size, int flags) { (void)origin; (void)size; (void)flags; return ""; }
const char* ISteamInput_GetGlyphSVGForActionOrigin(int origin, int flags) { (void)origin; (void)flags; return ""; }
const char* ISteamInput_GetGlyphForActionOrigin_Legacy(int origin) { (void)origin; return ""; }

// ---- ISteamController (old Steamworks.NET names for the input API) ----
int ISteamController_Init(void) {
  // bExplicitlyCallRunFrame=false: the bridge runs its own frame pump.
  return st_input_Init(steam_input(), 0);
}
int ISteamController_Shutdown(void) {
  return st_input_Shutdown(steam_input());
}
void ISteamController_RunFrame(void) {
  st_input_RunFrame(steam_input(), 0);
}
int ISteamController_GetConnectedControllers(u64* handles) {
  return st_input_GetConnectedControllers(steam_input(), handles);
}
int ISteamController_GetGamepadIndexForController(u64 handle) {
  return st_input_GetGamepadIndexForController(steam_input(), handle);
}
u64 ISteamController_GetControllerForGamepadIndex(int index) {
  return st_input_GetControllerForGamepadIndex(steam_input(), index);
}
void ISteamController_TriggerVibration(u64 handle, unsigned short left,
                                       unsigned short right) {
  st_input_TriggerVibration(steam_input(), handle, left, right);
}

// Struct-by-value returns. SysV ABI: a 2-byte struct returns in RAX
// (int 0 = zeroed), a 16-byte struct returns in RAX:RDX, a 40-byte
// struct returns via a hidden sret pointer as the first argument.
// There is no action backend in the bridge (no action sets are ever
// loaded), so the honest answer is "no action data" — zeroed — with a
// loud one-time log, not fabricated input.
struct controller_digital_action_data {
  unsigned char bState;
  unsigned char bActive;
};
struct controller_analog_action_data {
  int eMode;
  float x;
  float y;
  unsigned char bActive;
  unsigned char _pad[3];
};
static_assert(sizeof(controller_digital_action_data) == 2,
              "ControllerDigitalActionData_t must be 2 bytes");
static_assert(sizeof(controller_analog_action_data) == 16,
              "ControllerAnalogActionData_t must be 16 bytes");

controller_digital_action_data ISteamController_GetDigitalActionData(
    u64 handle, u64 action) {
  (void)handle;
  (void)action;
  static int warned;
  if (!warned) {
    warned = 1;
    fprintf(stderr,
            "[trt-steam] ISteamController_GetDigitalActionData: no action "
            "backend — returning zeroed data\n");
  }
  controller_digital_action_data out{};
  return out;
}
controller_analog_action_data ISteamController_GetAnalogActionData(
    u64 handle, u64 action) {
  (void)handle;
  (void)action;
  static int warned;
  if (!warned) {
    warned = 1;
    fprintf(stderr,
            "[trt-steam] ISteamController_GetAnalogActionData: no action "
            "backend — returning zeroed data\n");
  }
  controller_analog_action_data out{};
  return out;
}
// 40-byte struct: SysV passes a hidden sret pointer as arg 0. Mono
// marshals it the same way.
struct controller_motion_data {
  float rotQuatX, rotQuatY, rotQuatZ, rotQuatW;
  float posAccelX, posAccelY, posAccelZ;
  float rotVelX, rotVelY, rotVelZ;
};
static_assert(sizeof(controller_motion_data) == 40,
              "ControllerMotionData_t must be 40 bytes");

controller_motion_data ISteamController_GetMotionData(u64 handle) {
  (void)handle;
  static int warned;
  if (!warned) {
    warned = 1;
    fprintf(stderr,
            "[trt-steam] ISteamController_GetMotionData: no action backend "
            "— returning zeroed data\n");
  }
  controller_motion_data out{};
  return out;
}

// ---- ISteamFriends ----
const char* ISteamFriends_GetPersonaName(void) {
  return st_friends_GetPersonaName(steam_friends());
}
int ISteamFriends_GetPersonaState(void) {
  return st_friends_GetPersonaState(steam_friends());
}
const char* ISteamFriends_GetFriendPersonaName(u64 steam_id) {
  return st_friends_GetFriendPersonaName(steam_friends(), steam_id);
}
const char* ISteamFriends_GetFriendPersonaNameHistory(u64 steam_id, int index) {
  return st_friends_GetFriendPersonaNameHistory(steam_friends(), steam_id,
                                                index);
}
const char* ISteamFriends_GetPlayerNickname(u64 steam_id) {
  return st_friends_GetPlayerNickname(steam_friends(), steam_id);
}
const char* ISteamFriends_GetFriendsGroupName(unsigned short group_id) {
  return st_friends_GetFriendsGroupName(steam_friends(), group_id);
}
const char* ISteamFriends_GetClanName(u64 steam_id) {
  return st_friends_GetClanName(steam_friends(), steam_id);
}
const char* ISteamFriends_GetClanTag(u64 steam_id) {
  return st_friends_GetClanTag(steam_friends(), steam_id);
}
const char* ISteamFriends_GetFriendRichPresence(u64 steam_id,
                                                const char* key) {
  return st_friends_GetFriendRichPresence(steam_friends(), steam_id, key);
}
const char* ISteamFriends_GetFriendRichPresenceKeyByIndex(u64 steam_id,
                                                          int index) {
  return st_friends_GetFriendRichPresenceKeyByIndex(steam_friends(), steam_id,
                                                    index);
}

// ---- ISteamRemoteStorage (real local cloud-file store in the bridge) ----
int ISteamRemoteStorage_FileWrite(const char* name, const void* data,
                                  int len) {
  return st_rs_FileWrite(steam_rs(), name, data, len);
}
int ISteamRemoteStorage_FileRead(const char* name, void* data, int len) {
  return st_rs_FileRead(steam_rs(), name, data, len);
}
int ISteamRemoteStorage_FileForget(const char* name) {
  return st_rs_FileForget(steam_rs(), name);
}
int ISteamRemoteStorage_FileDelete(const char* name) {
  return st_rs_FileDelete(steam_rs(), name);
}
int ISteamRemoteStorage_FileExists(const char* name) {
  return st_rs_FileExists(steam_rs(), name);
}
int ISteamRemoteStorage_FilePersisted(const char* name) {
  return st_rs_FilePersisted(steam_rs(), name);
}
int ISteamRemoteStorage_GetFileSize(const char* name) {
  return st_rs_GetFileSize(steam_rs(), name);
}
long long ISteamRemoteStorage_GetFileTimestamp(const char* name) {
  return st_rs_GetFileTimestamp(steam_rs(), name);
}
int ISteamRemoteStorage_GetFileCount(void) {
  return st_rs_GetFileCount(steam_rs());
}
const char* ISteamRemoteStorage_GetFileNameAndSize(int index, int* size) {
  return st_rs_GetFileNameAndSize(steam_rs(), index, size);
}
int ISteamRemoteStorage_GetQuota(u64* total, u64* avail) {
  return st_rs_GetQuota(steam_rs(), total, avail);
}
int ISteamRemoteStorage_IsCloudEnabledForAccount(void) {
  return st_rs_IsCloudEnabledForAccount(steam_rs());
}
int ISteamRemoteStorage_IsCloudEnabledForApp(void) {
  return st_rs_IsCloudEnabledForApp(steam_rs());
}
void ISteamRemoteStorage_SetCloudEnabledForApp(int enabled) {
  st_rs_SetCloudEnabledForApp(steam_rs(), enabled);
}

// ---- ISteamUser ----
int ISteamUser_BLoggedOn(void) { int r = st_user_BLoggedOn(steam_user()); trt_core_log(r ? "steam-door: BLoggedOn -> 1" : "steam-door: BLoggedOn -> 0"); return r; }
u64 ISteamUser_GetSteamID(void) {
  // The managed signature returns a plain u64 in RAX. The bridge's
  // vtable function ALSO writes the hidden sret slot and returns the id
  // in RAX; call it directly and return the value.
  u64 tmp = 0;
  u64 r = st_user_GetSteamID(steam_user(), &tmp);
  char l[96]; std::snprintf(l,sizeof(l),"steam-door: GetSteamID -> %llu",(unsigned long long)r); trt_core_log(l);
  return r;
}
int ISteamUser_GetUserDataFolder(char* buf, int size) {
  return st_user_GetUserDataFolder(steam_user(), buf, size);
}

// ---- ISteamUserStats (real local backend; Terraria
// AchievementsSocialModule.Initialize Sleep-loops until
// RequestCurrentStats succeeds + UserStatsReceived arrives) ----
int ISteamUserStats_RequestCurrentStats(void) { int r = st_userstats_RequestCurrentStats(steam_userstats()); trt_core_log(r ? "steam-door: RequestCurrentStats -> 1" : "steam-door: RequestCurrentStats -> 0"); return r; }
int ISteamUserStats_GetStat(const char* n, i32* p) { return st_userstats_GetStatInt32(steam_userstats(), n, p); }
int ISteamUserStats_GetStat_(const char* n, float* p) { return st_userstats_GetStatFloat(steam_userstats(), n, p); }
int ISteamUserStats_SetStat(const char* n, i32 v) { return st_userstats_SetStatInt32(steam_userstats(), n, v); }
int ISteamUserStats_SetStat_(const char* n, float v) { return st_userstats_SetStatFloat(steam_userstats(), n, v); }
int ISteamUserStats_UpdateAvgRateStat(const char* n, float c, double s) { return st_userstats_UpdateAvgRateStat(steam_userstats(), n, c, s); }
int ISteamUserStats_GetAchievement(const char* n, u8* p) { int r = st_userstats_GetAchievement(steam_userstats(), n, p); char l[192]; std::snprintf(l,sizeof(l),"steam-door: GetAchievement(%s) -> %d achieved=%d", n?n:"(null)", r, p?*p:-1); trt_core_log(l); return r; }
int ISteamUserStats_SetAchievement(const char* n) { return st_userstats_SetAchievement(steam_userstats(), n); }
int ISteamUserStats_ClearAchievement(const char* n) { return st_userstats_ClearAchievement(steam_userstats(), n); }
int ISteamUserStats_GetAchievementAndUnlockTime(const char* n, u8* p, u32* t) { return st_userstats_GetAchievementAndUnlockTime(steam_userstats(), n, p, t); }
int ISteamUserStats_StoreStats(void) { return st_userstats_StoreStats(steam_userstats()); }
int ISteamUserStats_GetAchievementIcon(const char* n) { return st_userstats_GetAchievementIcon(steam_userstats(), n); }
int ISteamUserStats_IndicateAchievementProgress(const char* n, u32 c, u32 m) { return st_userstats_IndicateAchievementProgress(steam_userstats(), n, c, m); }
u32 ISteamUserStats_GetNumAchievements(void) { return st_userstats_GetNumAchievements(steam_userstats()); }
u64 ISteamUserStats_RequestUserStats(u64 u) { return st_userstats_RequestUserStats(steam_userstats(), u); }
int ISteamUserStats_GetUserStat(u64 u, const char* n, i32* p) { return st_userstats_GetUserStatInt32(steam_userstats(), u, n, p); }
int ISteamUserStats_GetUserStat_(u64 u, const char* n, float* p) { return st_userstats_GetUserStatFloat(steam_userstats(), u, n, p); }
int ISteamUserStats_GetUserAchievement(u64 u, const char* n, u8* p) { return st_userstats_GetUserAchievement(steam_userstats(), u, n, p); }
int ISteamUserStats_GetUserAchievementAndUnlockTime(u64 u, const char* n, u8* p, u32* t) { return st_userstats_GetUserAchievementAndUnlockTime(steam_userstats(), u, n, p, t); }
int ISteamUserStats_ResetAllStats(int a) { return st_userstats_ResetAllStats(steam_userstats(), a); }
u64 ISteamUserStats_FindOrCreateLeaderboard(const char* n, int s, int d) { return st_userstats_FindOrCreateLeaderboard(steam_userstats(), n, s, d); }
u64 ISteamUserStats_FindLeaderboard(const char* n) { return st_userstats_FindLeaderboard(steam_userstats(), n); }
int ISteamUserStats_GetLeaderboardEntryCount(u64 h) { return st_userstats_GetLeaderboardEntryCount(steam_userstats(), h); }
int ISteamUserStats_GetLeaderboardSortMethod(u64 h) { return st_userstats_GetLeaderboardSortMethod(steam_userstats(), h); }
int ISteamUserStats_GetLeaderboardDisplayType(u64 h) { return st_userstats_GetLeaderboardDisplayType(steam_userstats(), h); }
u64 ISteamUserStats_DownloadLeaderboardEntries(u64 h, int r, i32 a, i32 b) { return st_userstats_DownloadLeaderboardEntries(steam_userstats(), h, r, a, b); }
u64 ISteamUserStats_DownloadLeaderboardEntriesForUsers(u64 h, void* u, i32 c) { return st_userstats_DownloadLeaderboardEntriesForUsers(steam_userstats(), h, u, c); }
int ISteamUserStats_GetDownloadedLeaderboardEntry(u64 h, i32 i, void* e, void* d, i32 c) { return st_userstats_GetDownloadedLeaderboardEntry(steam_userstats(), h, i, e, d, c); }
u64 ISteamUserStats_UploadLeaderboardScore(u64 h, int m, i32 s, void* d, i32 c) { return st_userstats_UploadLeaderboardScore(steam_userstats(), h, m, s, d, c); }
u64 ISteamUserStats_AttachLeaderboardUGC(u64 h, u64 u) { return st_userstats_AttachLeaderboardUGC(steam_userstats(), h, u); }
u64 ISteamUserStats_GetNumberOfCurrentPlayers(void) { return st_userstats_GetNumberOfCurrentPlayers(steam_userstats()); }
u64 ISteamUserStats_RequestGlobalAchievementPercentages(void) { return st_userstats_RequestGlobalAchievementPercentages(steam_userstats()); }
i32 ISteamUserStats_GetMostAchievedAchievementInfo(char* n, u32 l, float* p, u8* a) { return st_userstats_GetMostAchievedAchievementInfo(steam_userstats(), n, l, p, a); }
i32 ISteamUserStats_GetNextMostAchievedAchievementInfo(i32 i, char* n, u32 l, float* p, u8* a) { return st_userstats_GetNextMostAchievedAchievementInfo(steam_userstats(), i, n, l, p, a); }
int ISteamUserStats_GetAchievementAchievedPercent(const char* n, float* p) { return st_userstats_GetAchievementAchievedPercent(steam_userstats(), n, p); }
u64 ISteamUserStats_RequestGlobalStats(i32 d) { return st_userstats_RequestGlobalStats(steam_userstats(), d); }
int ISteamUserStats_GetGlobalStat(const char* n, i64* p) { return st_userstats_GetGlobalStat(steam_userstats(), n, p); }
int ISteamUserStats_GetGlobalStat_(const char* n, double* p) { return st_userstats_GetGlobalStat_2(steam_userstats(), n, p); }
i32 ISteamUserStats_GetGlobalStatHistory(const char* n, void* p, u32 c) { return st_userstats_GetGlobalStatHistory(steam_userstats(), n, p, c); }
i32 ISteamUserStats_GetGlobalStatHistory_(const char* n, void* p, u32 c) { return st_userstats_GetGlobalStatHistory_2(steam_userstats(), n, p, c); }
const char* ISteamUserStats_GetAchievementDisplayAttribute(const char* ach,
                                                           const char* key) {
  return st_userstats_GetAchievementDisplayAttribute(steam_userstats(), ach,
                                                     key);
}
const char* ISteamUserStats_GetAchievementName(unsigned int index) {
  return st_userstats_GetAchievementName(steam_userstats(), index);
}
const char* ISteamUserStats_GetLeaderboardName(u64 leaderboard) {
  return st_userstats_GetLeaderboardName(steam_userstats(), leaderboard);
}

// ---- ISteamUtils ----
unsigned int ISteamUtils_GetSecondsSinceAppActive(void) {
  return st_utils_GetSecondsSinceAppActive(steam_utils());
}
unsigned int ISteamUtils_GetSecondsSinceComputerActive(void) {
  return st_utils_GetSecondsSinceComputerActive(steam_utils());
}
int ISteamUtils_GetConnectedUniverse(void) {
  return st_utils_GetConnectedUniverse(steam_utils());
}
unsigned int ISteamUtils_GetServerRealTime(void) {
  return st_utils_GetServerRealTime(steam_utils());
}
const char* ISteamUtils_GetIPCountry(void) {
  return st_utils_GetIPCountry(steam_utils());
}
unsigned char ISteamUtils_GetCurrentBatteryPower(void) {
  return st_utils_GetCurrentBatteryPower(steam_utils());
}
unsigned int ISteamUtils_GetAppID(void) { unsigned int r = st_utils_GetAppID(steam_utils()); char l[96]; std::snprintf(l,sizeof(l),"steam-door: GetAppID -> %u",r); trt_core_log(l); return r; }
const char* ISteamUtils_GetSteamUILanguage(void) {
  return st_utils_GetSteamUILanguage(steam_utils());
}

// Newer Steamworks.NET ISteamUtils (Terraria PlatformSocialModule):
// Xbox is not a Steam Deck / no overlay text filter; honest answers.
int ISteamUtils_IsSteamRunningOnSteamDeck(void) { trt_core_log("steam-door: IsSteamRunningOnSteamDeck -> 0"); return 0; }
int ISteamUtils_InitFilterText(unsigned int) { return 1; }
int ISteamUtils_FilterText(int, unsigned long long, const char* in, char* out, unsigned int out_len) {
  if (!in || !out || !out_len) return 0;
  unsigned int i = 0; while (in[i] && i + 1 < out_len) { out[i] = in[i]; ++i; } out[i] = 0;
  return (int)i;
}
int ISteamUtils_GetIPv6ConnectivityState(int) { return 0; }
int ISteamUtils_SetGameLauncherMode(int) { return 0; }
int ISteamUtils_DismissGamepadTextInput(void) { return 0; }
int ISteamUtils_ShowFloatingGamepadTextInput(int, int, int, int, int) { return 0; }
int ISteamGameServerUtils_IsSteamRunningOnSteamDeck(void) { return 0; }
int ISteamGameServerUtils_InitFilterText(unsigned int) { return 1; }
int ISteamGameServerUtils_FilterText(int, unsigned long long, const char* in, char* out, unsigned int out_len) {
  return ISteamUtils_FilterText(0, 0, in, out, out_len);
}
int ISteamGameServerUtils_GetIPv6ConnectivityState(int) { return 0; }
int ISteamGameServerUtils_SetGameLauncherMode(int) { return 0; }
int ISteamGameServerUtils_DismissGamepadTextInput(void) { return 0; }
int ISteamGameServerUtils_ShowFloatingGamepadTextInput(int, int, int, int, int) { return 0; }

// Interface getters the generated fail-visible file would return NULL
// for; CSteamAPIContext.Init treats a NULL getter as init failure
// (Terraria: Error.LaunchFromSteam), so route them to the bridge.
extern "C" {
void* TRT_GUEST_ABI st_client_GetISteamMusicRemote(void*, int, int, const char*);
void* TRT_GUEST_ABI st_client_GetISteamHTMLSurface(void*, int, int, const char*);
void* TRT_GUEST_ABI st_client_GetISteamInventory(void*, int, int, const char*);
void* TRT_GUEST_ABI st_client_GetISteamVideo(void*, int, int, const char*);
}
void* ISteamClient_GetISteamMusicRemote(int user, int pipe, const char* version) {
  void* r = st_client_GetISteamMusicRemote(steam_client(), pipe, user, version);
  trt_core_log(r ? "steam-door: GetISteamMusicRemote -> ok" : "steam-door: GetISteamMusicRemote -> NULL");
  return r;
}
void* ISteamClient_GetISteamHTMLSurface(int user, int pipe, const char* version) {
  void* r = st_client_GetISteamHTMLSurface(steam_client(), pipe, user, version);
  trt_core_log(r ? "steam-door: GetISteamHTMLSurface -> ok" : "steam-door: GetISteamHTMLSurface -> NULL");
  return r;
}
void* ISteamClient_GetISteamInventory(int user, int pipe, const char* version) {
  void* r = st_client_GetISteamInventory(steam_client(), pipe, user, version);
  trt_core_log(r ? "steam-door: GetISteamInventory -> ok" : "steam-door: GetISteamInventory -> NULL");
  return r;
}
void* ISteamClient_GetISteamVideo(int user, int pipe, const char* version) {
  void* r = st_client_GetISteamVideo(steam_client(), pipe, user, version);
  trt_core_log(r ? "steam-door: GetISteamVideo -> ok" : "steam-door: GetISteamVideo -> NULL");
  return r;
}

#define SteamInternal_CreateInterface_ SteamInternal_CreateInterface_failvisible
#define ISteamClient_GetISteamMusicRemote ISteamClient_GetISteamMusicRemote_failvisible
#define ISteamClient_GetISteamHTMLSurface ISteamClient_GetISteamHTMLSurface_failvisible
#define ISteamClient_GetISteamInventory ISteamClient_GetISteamInventory_failvisible
#define ISteamClient_GetISteamVideo ISteamClient_GetISteamVideo_failvisible
// ---- fail-visible: everything the bridge does not implement ----
#include "gen/gen_steam_failvisible.inc"
#undef SteamInternal_CreateInterface_
#undef ISteamClient_GetISteamMusicRemote
#undef ISteamClient_GetISteamHTMLSurface
#undef ISteamClient_GetISteamInventory
#undef ISteamClient_GetISteamVideo
// Generated: new Steamworks.NET P/Invokes are SteamAPI_ISteam* with an
// explicit self pointer first; the door functions above use the old
// Steamworks.NET convention (no self). These wrappers drop self and
// forward integer/pointer register args. Float args/returns are not
// forwarded correctly by this generic shape (known limitation; the
// interface getters and integer/pointer methods Terraria calls are).

uintptr_t SteamAPI_ISteamAppList_GetAppBuildId(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamAppList_GetAppBuildId)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamAppList_GetAppInstallDir(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamAppList_GetAppInstallDir)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamAppList_GetAppName(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamAppList_GetAppName)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamAppList_GetInstalledApps(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamAppList_GetInstalledApps)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamAppList_GetNumInstalledApps(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamAppList_GetNumInstalledApps)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamApps_BGetDLCDataByIndex(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamApps_BGetDLCDataByIndex)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamApps_BIsAppInstalled(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamApps_BIsAppInstalled)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamApps_BIsCybercafe(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamApps_BIsCybercafe)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamApps_BIsDlcInstalled(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamApps_BIsDlcInstalled)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamApps_BIsLowViolence(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamApps_BIsLowViolence)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamApps_BIsSubscribed(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamApps_BIsSubscribed)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamApps_BIsSubscribedApp(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamApps_BIsSubscribedApp)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamApps_BIsSubscribedFromFreeWeekend(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamApps_BIsSubscribedFromFreeWeekend)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamApps_BIsVACBanned(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamApps_BIsVACBanned)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamApps_GetAppBuildId(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamApps_GetAppBuildId)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamApps_GetAppInstallDir(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamApps_GetAppInstallDir)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamApps_GetAppOwner(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamApps_GetAppOwner)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamApps_GetAvailableGameLanguages(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamApps_GetAvailableGameLanguages)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamApps_GetCurrentBetaName(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamApps_GetCurrentBetaName)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamApps_GetCurrentGameLanguage(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamApps_GetCurrentGameLanguage)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamApps_GetDLCCount(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamApps_GetDLCCount)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamApps_GetDlcDownloadProgress(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamApps_GetDlcDownloadProgress)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamApps_GetEarliestPurchaseUnixTime(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamApps_GetEarliestPurchaseUnixTime)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamApps_GetFileDetails(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamApps_GetFileDetails)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamApps_GetInstalledDepots(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamApps_GetInstalledDepots)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamApps_GetLaunchQueryParam(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamApps_GetLaunchQueryParam)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamApps_InstallDLC(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamApps_InstallDLC)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamApps_MarkContentCorrupt(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamApps_MarkContentCorrupt)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamApps_RequestAllProofOfPurchaseKeys(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamApps_RequestAllProofOfPurchaseKeys)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamApps_RequestAppProofOfPurchaseKey(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamApps_RequestAppProofOfPurchaseKey)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamApps_UninstallDLC(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamApps_UninstallDLC)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_BReleaseSteamPipe(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_BReleaseSteamPipe)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_BShutdownIfAllPipesClosed(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_BShutdownIfAllPipesClosed)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_ConnectToGlobalUser(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_ConnectToGlobalUser)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_CreateLocalUser(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_CreateLocalUser)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_CreateSteamPipe(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_CreateSteamPipe)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetIPCCallCount(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetIPCCallCount)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamAppList(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamAppList)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamApps(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamApps)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamController(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamController)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamFriends(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamFriends)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamGameServer(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamGameServer)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamGameServerStats(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamGameServerStats)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamGenericInterface(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamGenericInterface)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamHTMLSurface(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamHTMLSurface)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamHTTP(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamHTTP)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamInventory(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamInventory)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamMatchmaking(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamMatchmaking)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamMatchmakingServers(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamMatchmakingServers)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamMusic(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamMusic)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamMusicRemote(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamMusicRemote)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamNetworking(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamNetworking)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamRemoteStorage(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamRemoteStorage)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamScreenshots(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamScreenshots)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamUGC(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamUGC)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamUnifiedMessages(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamUnifiedMessages)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamUser(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamUser)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamUserStats(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamUserStats)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamUtils(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamUtils)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamVideo(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamVideo)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_ReleaseUser(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_ReleaseUser)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_SetLocalIPBinding(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_SetLocalIPBinding)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_SetWarningMessageHook(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_SetWarningMessageHook)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamController_ActivateActionSet(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamController_ActivateActionSet)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamController_GetActionSetHandle(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamController_GetActionSetHandle)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamController_GetAnalogActionData(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamController_GetAnalogActionData)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamController_GetAnalogActionHandle(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamController_GetAnalogActionHandle)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamController_GetAnalogActionOrigins(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamController_GetAnalogActionOrigins)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamController_GetConnectedControllers(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamController_GetConnectedControllers)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamController_GetControllerForGamepadIndex(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamController_GetControllerForGamepadIndex)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamController_GetCurrentActionSet(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamController_GetCurrentActionSet)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamController_GetDigitalActionData(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamController_GetDigitalActionData)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamController_GetDigitalActionHandle(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamController_GetDigitalActionHandle)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamController_GetDigitalActionOrigins(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamController_GetDigitalActionOrigins)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamController_GetGamepadIndexForController(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamController_GetGamepadIndexForController)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamController_GetGlyphForActionOrigin(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamController_GetGlyphForActionOrigin)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamController_GetMotionData(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamController_GetMotionData)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamController_GetStringForActionOrigin(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamController_GetStringForActionOrigin)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamController_Init(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamController_Init)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamController_RunFrame(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamController_RunFrame)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamController_SetLEDColor(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamController_SetLEDColor)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamController_ShowAnalogActionOrigins(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamController_ShowAnalogActionOrigins)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamController_ShowBindingPanel(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamController_ShowBindingPanel)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamController_ShowDigitalActionOrigins(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamController_ShowDigitalActionOrigins)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamController_Shutdown(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamController_Shutdown)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamController_StopAnalogActionMomentum(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamController_StopAnalogActionMomentum)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamController_TriggerHapticPulse(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamController_TriggerHapticPulse)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamController_TriggerRepeatedHapticPulse(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamController_TriggerRepeatedHapticPulse)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamController_TriggerVibration(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamController_TriggerVibration)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_ActivateGameOverlay(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_ActivateGameOverlay)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_ActivateGameOverlayInviteDialog(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_ActivateGameOverlayInviteDialog)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_ActivateGameOverlayToStore(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_ActivateGameOverlayToStore)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_ActivateGameOverlayToUser(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_ActivateGameOverlayToUser)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_ActivateGameOverlayToWebPage(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_ActivateGameOverlayToWebPage)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_ClearRichPresence(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_ClearRichPresence)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_CloseClanChatWindowInSteam(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_CloseClanChatWindowInSteam)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_DownloadClanActivityCounts(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_DownloadClanActivityCounts)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_EnumerateFollowingList(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_EnumerateFollowingList)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetChatMemberByIndex(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetChatMemberByIndex)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetClanActivityCounts(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetClanActivityCounts)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetClanByIndex(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetClanByIndex)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetClanChatMemberCount(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetClanChatMemberCount)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetClanChatMessage(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetClanChatMessage)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetClanCount(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetClanCount)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetClanName(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetClanName)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetClanOfficerByIndex(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetClanOfficerByIndex)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetClanOfficerCount(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetClanOfficerCount)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetClanOwner(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetClanOwner)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetClanTag(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetClanTag)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetCoplayFriend(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetCoplayFriend)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetCoplayFriendCount(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetCoplayFriendCount)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetFollowerCount(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetFollowerCount)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetFriendByIndex(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetFriendByIndex)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetFriendCoplayGame(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetFriendCoplayGame)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetFriendCoplayTime(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetFriendCoplayTime)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetFriendCount(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetFriendCount)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetFriendCountFromSource(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetFriendCountFromSource)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetFriendFromSourceByIndex(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetFriendFromSourceByIndex)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetFriendGamePlayed(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetFriendGamePlayed)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetFriendMessage(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetFriendMessage)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetFriendPersonaName(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetFriendPersonaName)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetFriendPersonaNameHistory(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetFriendPersonaNameHistory)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetFriendPersonaState(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetFriendPersonaState)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetFriendRelationship(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetFriendRelationship)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetFriendRichPresence(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetFriendRichPresence)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetFriendRichPresenceKeyByIndex(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetFriendRichPresenceKeyByIndex)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetFriendRichPresenceKeyCount(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetFriendRichPresenceKeyCount)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetFriendSteamLevel(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetFriendSteamLevel)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetFriendsGroupCount(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetFriendsGroupCount)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetFriendsGroupIDByIndex(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetFriendsGroupIDByIndex)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetFriendsGroupMembersCount(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetFriendsGroupMembersCount)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetFriendsGroupMembersList(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetFriendsGroupMembersList)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetFriendsGroupName(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetFriendsGroupName)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetLargeFriendAvatar(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetLargeFriendAvatar)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetMediumFriendAvatar(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetMediumFriendAvatar)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetPersonaName(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetPersonaName)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetPersonaState(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetPersonaState)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetPlayerNickname(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetPlayerNickname)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetSmallFriendAvatar(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetSmallFriendAvatar)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_GetUserRestrictions(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_GetUserRestrictions)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_HasFriend(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_HasFriend)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_InviteUserToGame(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_InviteUserToGame)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_IsClanChatAdmin(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_IsClanChatAdmin)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_IsClanChatWindowOpenInSteam(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_IsClanChatWindowOpenInSteam)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_IsFollowing(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_IsFollowing)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_IsUserInSource(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_IsUserInSource)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_JoinClanChatRoom(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_JoinClanChatRoom)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_LeaveClanChatRoom(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_LeaveClanChatRoom)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_OpenClanChatWindowInSteam(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_OpenClanChatWindowInSteam)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_ReplyToFriendMessage(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_ReplyToFriendMessage)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_RequestClanOfficerList(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_RequestClanOfficerList)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_RequestFriendRichPresence(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_RequestFriendRichPresence)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_RequestUserInformation(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_RequestUserInformation)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_SendClanChatMessage(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_SendClanChatMessage)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_SetInGameVoiceSpeaking(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_SetInGameVoiceSpeaking)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_SetListenForFriendsMessages(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_SetListenForFriendsMessages)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_SetPersonaName(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_SetPersonaName)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_SetPlayedWith(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_SetPlayedWith)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamFriends_SetRichPresence(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamFriends_SetRichPresence)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerHTTP_CreateCookieContainer(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerHTTP_CreateCookieContainer)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerHTTP_CreateHTTPRequest(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerHTTP_CreateHTTPRequest)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerHTTP_DeferHTTPRequest(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerHTTP_DeferHTTPRequest)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerHTTP_GetHTTPDownloadProgressPct(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerHTTP_GetHTTPDownloadProgressPct)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerHTTP_GetHTTPRequestWasTimedOut(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerHTTP_GetHTTPRequestWasTimedOut)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerHTTP_GetHTTPResponseBodyData(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerHTTP_GetHTTPResponseBodyData)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerHTTP_GetHTTPResponseBodySize(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerHTTP_GetHTTPResponseBodySize)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerHTTP_GetHTTPResponseHeaderSize(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerHTTP_GetHTTPResponseHeaderSize)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerHTTP_GetHTTPResponseHeaderValue(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerHTTP_GetHTTPResponseHeaderValue)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerHTTP_GetHTTPStreamingResponseBodyData(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerHTTP_GetHTTPStreamingResponseBodyData)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerHTTP_PrioritizeHTTPRequest(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerHTTP_PrioritizeHTTPRequest)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerHTTP_ReleaseCookieContainer(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerHTTP_ReleaseCookieContainer)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerHTTP_ReleaseHTTPRequest(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerHTTP_ReleaseHTTPRequest)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerHTTP_SendHTTPRequest(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerHTTP_SendHTTPRequest)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerHTTP_SendHTTPRequestAndStreamResponse(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerHTTP_SendHTTPRequestAndStreamResponse)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerHTTP_SetCookie(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerHTTP_SetCookie)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerHTTP_SetHTTPRequestAbsoluteTimeoutMS(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerHTTP_SetHTTPRequestAbsoluteTimeoutMS)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerHTTP_SetHTTPRequestContextValue(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerHTTP_SetHTTPRequestContextValue)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerHTTP_SetHTTPRequestCookieContainer(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerHTTP_SetHTTPRequestCookieContainer)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerHTTP_SetHTTPRequestGetOrPostParameter(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerHTTP_SetHTTPRequestGetOrPostParameter)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerHTTP_SetHTTPRequestHeaderValue(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerHTTP_SetHTTPRequestHeaderValue)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerHTTP_SetHTTPRequestNetworkActivityTimeout(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerHTTP_SetHTTPRequestNetworkActivityTimeout)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerHTTP_SetHTTPRequestRawPostBody(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerHTTP_SetHTTPRequestRawPostBody)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerHTTP_SetHTTPRequestRequiresVerifiedCertificate(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerHTTP_SetHTTPRequestRequiresVerifiedCertificate)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerHTTP_SetHTTPRequestUserAgentInfo(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerHTTP_SetHTTPRequestUserAgentInfo)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerInventory_AddPromoItem(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerInventory_AddPromoItem)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerInventory_AddPromoItems(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerInventory_AddPromoItems)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerInventory_CheckResultSteamID(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerInventory_CheckResultSteamID)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerInventory_ConsumeItem(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerInventory_ConsumeItem)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerInventory_DeserializeResult(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerInventory_DeserializeResult)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerInventory_DestroyResult(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerInventory_DestroyResult)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerInventory_ExchangeItems(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerInventory_ExchangeItems)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerInventory_GenerateItems(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerInventory_GenerateItems)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerInventory_GetAllItems(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerInventory_GetAllItems)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerInventory_GetEligiblePromoItemDefinitionIDs(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerInventory_GetEligiblePromoItemDefinitionIDs)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerInventory_GetItemDefinitionIDs(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerInventory_GetItemDefinitionIDs)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerInventory_GetItemDefinitionProperty(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerInventory_GetItemDefinitionProperty)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerInventory_GetItemsByID(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerInventory_GetItemsByID)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerInventory_GetResultItemProperty(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerInventory_GetResultItemProperty)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerInventory_GetResultItems(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerInventory_GetResultItems)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerInventory_GetResultStatus(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerInventory_GetResultStatus)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerInventory_GetResultTimestamp(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerInventory_GetResultTimestamp)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerInventory_GrantPromoItems(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerInventory_GrantPromoItems)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerInventory_LoadItemDefinitions(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerInventory_LoadItemDefinitions)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerInventory_RequestEligiblePromoItemDefinitionsIDs(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerInventory_RequestEligiblePromoItemDefinitionsIDs)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerInventory_SendItemDropHeartbeat(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerInventory_SendItemDropHeartbeat)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerInventory_SerializeResult(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerInventory_SerializeResult)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerInventory_TradeItems(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerInventory_TradeItems)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerInventory_TransferItemQuantity(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerInventory_TransferItemQuantity)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerInventory_TriggerItemDrop(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerInventory_TriggerItemDrop)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerNetworking_AcceptP2PSessionWithUser(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerNetworking_AcceptP2PSessionWithUser)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerNetworking_AllowP2PPacketRelay(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerNetworking_AllowP2PPacketRelay)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerNetworking_CloseP2PChannelWithUser(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerNetworking_CloseP2PChannelWithUser)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerNetworking_CloseP2PSessionWithUser(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerNetworking_CloseP2PSessionWithUser)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerNetworking_CreateConnectionSocket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerNetworking_CreateConnectionSocket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerNetworking_CreateListenSocket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerNetworking_CreateListenSocket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerNetworking_CreateP2PConnectionSocket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerNetworking_CreateP2PConnectionSocket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerNetworking_DestroyListenSocket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerNetworking_DestroyListenSocket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerNetworking_DestroySocket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerNetworking_DestroySocket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerNetworking_GetListenSocketInfo(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerNetworking_GetListenSocketInfo)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerNetworking_GetMaxPacketSize(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerNetworking_GetMaxPacketSize)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerNetworking_GetP2PSessionState(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerNetworking_GetP2PSessionState)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerNetworking_GetSocketConnectionType(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerNetworking_GetSocketConnectionType)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerNetworking_GetSocketInfo(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerNetworking_GetSocketInfo)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerNetworking_IsDataAvailable(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerNetworking_IsDataAvailable)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerNetworking_IsDataAvailableOnSocket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerNetworking_IsDataAvailableOnSocket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerNetworking_IsP2PPacketAvailable(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerNetworking_IsP2PPacketAvailable)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerNetworking_ReadP2PPacket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerNetworking_ReadP2PPacket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerNetworking_RetrieveData(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerNetworking_RetrieveData)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerNetworking_RetrieveDataFromSocket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerNetworking_RetrieveDataFromSocket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerNetworking_SendDataOnSocket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerNetworking_SendDataOnSocket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerNetworking_SendP2PPacket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerNetworking_SendP2PPacket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerStats_ClearUserAchievement(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerStats_ClearUserAchievement)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerStats_GetUserAchievement(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerStats_GetUserAchievement)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerStats_GetUserStat(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerStats_GetUserStat)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerStats_GetUserStat_(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerStats_GetUserStat_)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerStats_RequestUserStats(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerStats_RequestUserStats)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerStats_SetUserAchievement(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerStats_SetUserAchievement)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerStats_SetUserStat(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerStats_SetUserStat)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerStats_SetUserStat_(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerStats_SetUserStat_)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerStats_StoreUserStats(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerStats_StoreUserStats)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerStats_UpdateUserAvgRateStat(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerStats_UpdateUserAvgRateStat)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_AddDependency(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_AddDependency)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_AddExcludedTag(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_AddExcludedTag)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_AddItemKeyValueTag(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_AddItemKeyValueTag)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_AddItemPreviewFile(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_AddItemPreviewFile)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_AddItemPreviewVideo(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_AddItemPreviewVideo)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_AddItemToFavorites(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_AddItemToFavorites)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_AddRequiredKeyValueTag(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_AddRequiredKeyValueTag)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_AddRequiredTag(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_AddRequiredTag)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_BInitWorkshopForGameServer(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_BInitWorkshopForGameServer)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_CreateItem(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_CreateItem)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_CreateQueryAllUGCRequest(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_CreateQueryAllUGCRequest)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_CreateQueryUGCDetailsRequest(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_CreateQueryUGCDetailsRequest)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_CreateQueryUserUGCRequest(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_CreateQueryUserUGCRequest)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_DownloadItem(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_DownloadItem)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_GetItemDownloadInfo(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_GetItemDownloadInfo)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_GetItemInstallInfo(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_GetItemInstallInfo)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_GetItemState(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_GetItemState)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_GetItemUpdateProgress(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_GetItemUpdateProgress)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_GetNumSubscribedItems(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_GetNumSubscribedItems)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_GetQueryUGCAdditionalPreview(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_GetQueryUGCAdditionalPreview)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_GetQueryUGCChildren(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_GetQueryUGCChildren)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_GetQueryUGCKeyValueTag(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_GetQueryUGCKeyValueTag)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_GetQueryUGCMetadata(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_GetQueryUGCMetadata)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_GetQueryUGCNumAdditionalPreviews(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_GetQueryUGCNumAdditionalPreviews)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_GetQueryUGCNumKeyValueTags(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_GetQueryUGCNumKeyValueTags)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_GetQueryUGCPreviewURL(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_GetQueryUGCPreviewURL)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_GetQueryUGCResult(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_GetQueryUGCResult)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_GetQueryUGCStatistic(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_GetQueryUGCStatistic)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_GetSubscribedItems(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_GetSubscribedItems)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_GetUserItemVote(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_GetUserItemVote)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_ReleaseQueryUGCRequest(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_ReleaseQueryUGCRequest)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_RemoveDependency(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_RemoveDependency)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_RemoveItemFromFavorites(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_RemoveItemFromFavorites)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_RemoveItemKeyValueTags(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_RemoveItemKeyValueTags)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_RemoveItemPreview(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_RemoveItemPreview)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_RequestUGCDetails(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_RequestUGCDetails)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SendQueryUGCRequest(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SendQueryUGCRequest)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SetAllowCachedResponse(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SetAllowCachedResponse)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SetCloudFileNameFilter(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SetCloudFileNameFilter)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SetItemContent(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SetItemContent)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SetItemDescription(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SetItemDescription)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SetItemMetadata(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SetItemMetadata)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SetItemPreview(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SetItemPreview)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SetItemTags(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SetItemTags)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SetItemTitle(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SetItemTitle)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SetItemUpdateLanguage(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SetItemUpdateLanguage)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SetItemVisibility(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SetItemVisibility)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SetLanguage(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SetLanguage)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SetMatchAnyTag(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SetMatchAnyTag)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SetRankedByTrendDays(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SetRankedByTrendDays)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SetReturnAdditionalPreviews(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SetReturnAdditionalPreviews)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SetReturnChildren(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SetReturnChildren)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SetReturnKeyValueTags(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SetReturnKeyValueTags)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SetReturnLongDescription(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SetReturnLongDescription)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SetReturnMetadata(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SetReturnMetadata)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SetReturnOnlyIDs(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SetReturnOnlyIDs)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SetReturnPlaytimeStats(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SetReturnPlaytimeStats)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SetReturnTotalOnly(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SetReturnTotalOnly)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SetSearchText(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SetSearchText)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SetUserItemVote(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SetUserItemVote)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_StartItemUpdate(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_StartItemUpdate)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_StartPlaytimeTracking(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_StartPlaytimeTracking)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_StopPlaytimeTracking(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_StopPlaytimeTracking)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_StopPlaytimeTrackingForAllItems(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_StopPlaytimeTrackingForAllItems)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SubmitItemUpdate(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SubmitItemUpdate)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SubscribeItem(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SubscribeItem)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_SuspendDownloads(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_SuspendDownloads)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_UnsubscribeItem(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_UnsubscribeItem)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_UpdateItemPreviewFile(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_UpdateItemPreviewFile)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUGC_UpdateItemPreviewVideo(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUGC_UpdateItemPreviewVideo)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_BOverlayNeedsPresent(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_BOverlayNeedsPresent)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_CheckFileSignature(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_CheckFileSignature)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_GetAPICallFailureReason(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_GetAPICallFailureReason)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_GetAPICallResult(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_GetAPICallResult)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_GetAppID(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_GetAppID)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_GetCSERIPPort(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_GetCSERIPPort)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_GetConnectedUniverse(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_GetConnectedUniverse)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_GetCurrentBatteryPower(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_GetCurrentBatteryPower)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_GetEnteredGamepadTextInput(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_GetEnteredGamepadTextInput)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_GetEnteredGamepadTextLength(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_GetEnteredGamepadTextLength)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_GetIPCCallCount(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_GetIPCCallCount)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_GetIPCountry(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_GetIPCountry)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_GetImageRGBA(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_GetImageRGBA)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_GetImageSize(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_GetImageSize)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_GetSecondsSinceAppActive(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_GetSecondsSinceAppActive)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_GetSecondsSinceComputerActive(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_GetSecondsSinceComputerActive)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_GetServerRealTime(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_GetServerRealTime)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_GetSteamUILanguage(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_GetSteamUILanguage)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_IsAPICallCompleted(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_IsAPICallCompleted)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_IsOverlayEnabled(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_IsOverlayEnabled)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_IsSteamInBigPictureMode(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_IsSteamInBigPictureMode)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_IsSteamRunningInVR(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_IsSteamRunningInVR)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_IsVRHeadsetStreamingEnabled(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_IsVRHeadsetStreamingEnabled)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_SetOverlayNotificationInset(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_SetOverlayNotificationInset)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_SetOverlayNotificationPosition(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_SetOverlayNotificationPosition)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_SetVRHeadsetStreamingEnabled(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_SetVRHeadsetStreamingEnabled)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_SetWarningMessageHook(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_SetWarningMessageHook)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_ShowGamepadTextInput(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_ShowGamepadTextInput)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_StartVRDashboard(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_StartVRDashboard)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_AssociateWithClan(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_AssociateWithClan)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_BLoggedOn(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_BLoggedOn)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_BSecure(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_BSecure)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_BUpdateUserData(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_BUpdateUserData)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_BeginAuthSession(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_BeginAuthSession)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_CancelAuthTicket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_CancelAuthTicket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_ClearAllKeyValues(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_ClearAllKeyValues)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_ComputeNewPlayerCompatibility(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_ComputeNewPlayerCompatibility)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_CreateUnauthenticatedUserConnection(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_CreateUnauthenticatedUserConnection)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_EnableHeartbeats(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_EnableHeartbeats)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_EndAuthSession(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_EndAuthSession)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_ForceHeartbeat(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_ForceHeartbeat)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_GetAuthSessionTicket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_GetAuthSessionTicket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_GetGameplayStats(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_GetGameplayStats)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_GetNextOutgoingPacket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_GetNextOutgoingPacket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_GetPublicIP(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_GetPublicIP)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_GetServerReputation(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_GetServerReputation)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_GetSteamID(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_GetSteamID)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_HandleIncomingPacket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_HandleIncomingPacket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_InitGameServer(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_InitGameServer)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_LogOff(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_LogOff)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_LogOn(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_LogOn)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_LogOnAnonymous(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_LogOnAnonymous)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_RequestUserGroupStatus(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_RequestUserGroupStatus)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_SendUserConnectAndAuthenticate(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_SendUserConnectAndAuthenticate)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_SendUserDisconnect(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_SendUserDisconnect)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_SetBotPlayerCount(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_SetBotPlayerCount)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_SetDedicatedServer(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_SetDedicatedServer)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_SetGameData(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_SetGameData)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_SetGameDescription(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_SetGameDescription)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_SetGameTags(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_SetGameTags)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_SetHeartbeatInterval(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_SetHeartbeatInterval)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_SetKeyValue(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_SetKeyValue)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_SetMapName(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_SetMapName)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_SetMaxPlayerCount(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_SetMaxPlayerCount)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_SetModDir(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_SetModDir)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_SetPasswordProtected(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_SetPasswordProtected)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_SetProduct(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_SetProduct)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_SetRegion(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_SetRegion)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_SetServerName(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_SetServerName)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_SetSpectatorPort(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_SetSpectatorPort)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_SetSpectatorServerName(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_SetSpectatorServerName)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_UserHasLicenseForApp(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_UserHasLicenseForApp)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServer_WasRestartRequested(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServer_WasRestartRequested)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_AddHeader(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_AddHeader)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_AllowStartRequest(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_AllowStartRequest)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_CopyToClipboard(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_CopyToClipboard)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_CreateBrowser(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_CreateBrowser)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_ExecuteJavascript(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_ExecuteJavascript)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_FileLoadDialogResponse(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_FileLoadDialogResponse)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_Find(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_Find)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_GetLinkAtPosition(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_GetLinkAtPosition)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_GoBack(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_GoBack)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_GoForward(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_GoForward)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_Init(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_Init)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_JSDialogResponse(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_JSDialogResponse)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_KeyChar(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_KeyChar)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_KeyDown(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_KeyDown)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_KeyUp(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_KeyUp)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_LoadURL(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_LoadURL)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_MouseDoubleClick(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_MouseDoubleClick)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_MouseDown(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_MouseDown)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_MouseMove(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_MouseMove)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_MouseUp(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_MouseUp)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_MouseWheel(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_MouseWheel)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_PasteFromClipboard(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_PasteFromClipboard)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_Reload(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_Reload)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_RemoveBrowser(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_RemoveBrowser)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_SetBackgroundMode(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_SetBackgroundMode)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_SetCookie(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_SetCookie)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_SetHorizontalScroll(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_SetHorizontalScroll)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_SetKeyFocus(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_SetKeyFocus)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_SetPageScaleFactor(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_SetPageScaleFactor)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_SetSize(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_SetSize)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_SetVerticalScroll(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_SetVerticalScroll)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_Shutdown(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_Shutdown)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_StopFind(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_StopFind)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_StopLoad(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_StopLoad)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTMLSurface_ViewSource(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTMLSurface_ViewSource)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTTP_CreateCookieContainer(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTTP_CreateCookieContainer)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTTP_CreateHTTPRequest(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTTP_CreateHTTPRequest)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTTP_DeferHTTPRequest(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTTP_DeferHTTPRequest)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTTP_GetHTTPDownloadProgressPct(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTTP_GetHTTPDownloadProgressPct)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTTP_GetHTTPRequestWasTimedOut(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTTP_GetHTTPRequestWasTimedOut)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTTP_GetHTTPResponseBodyData(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTTP_GetHTTPResponseBodyData)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTTP_GetHTTPResponseBodySize(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTTP_GetHTTPResponseBodySize)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTTP_GetHTTPResponseHeaderSize(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTTP_GetHTTPResponseHeaderSize)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTTP_GetHTTPResponseHeaderValue(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTTP_GetHTTPResponseHeaderValue)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTTP_GetHTTPStreamingResponseBodyData(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTTP_GetHTTPStreamingResponseBodyData)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTTP_PrioritizeHTTPRequest(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTTP_PrioritizeHTTPRequest)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTTP_ReleaseCookieContainer(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTTP_ReleaseCookieContainer)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTTP_ReleaseHTTPRequest(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTTP_ReleaseHTTPRequest)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTTP_SendHTTPRequest(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTTP_SendHTTPRequest)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTTP_SendHTTPRequestAndStreamResponse(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTTP_SendHTTPRequestAndStreamResponse)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTTP_SetCookie(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTTP_SetCookie)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTTP_SetHTTPRequestAbsoluteTimeoutMS(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTTP_SetHTTPRequestAbsoluteTimeoutMS)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTTP_SetHTTPRequestContextValue(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTTP_SetHTTPRequestContextValue)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTTP_SetHTTPRequestCookieContainer(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTTP_SetHTTPRequestCookieContainer)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTTP_SetHTTPRequestGetOrPostParameter(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTTP_SetHTTPRequestGetOrPostParameter)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTTP_SetHTTPRequestHeaderValue(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTTP_SetHTTPRequestHeaderValue)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTTP_SetHTTPRequestNetworkActivityTimeout(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTTP_SetHTTPRequestNetworkActivityTimeout)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTTP_SetHTTPRequestRawPostBody(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTTP_SetHTTPRequestRawPostBody)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTTP_SetHTTPRequestRequiresVerifiedCertificate(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTTP_SetHTTPRequestRequiresVerifiedCertificate)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamHTTP_SetHTTPRequestUserAgentInfo(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamHTTP_SetHTTPRequestUserAgentInfo)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInventory_AddPromoItem(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInventory_AddPromoItem)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInventory_AddPromoItems(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInventory_AddPromoItems)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInventory_CheckResultSteamID(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInventory_CheckResultSteamID)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInventory_ConsumeItem(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInventory_ConsumeItem)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInventory_DeserializeResult(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInventory_DeserializeResult)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInventory_DestroyResult(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInventory_DestroyResult)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInventory_ExchangeItems(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInventory_ExchangeItems)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInventory_GenerateItems(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInventory_GenerateItems)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInventory_GetAllItems(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInventory_GetAllItems)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInventory_GetEligiblePromoItemDefinitionIDs(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInventory_GetEligiblePromoItemDefinitionIDs)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInventory_GetItemDefinitionIDs(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInventory_GetItemDefinitionIDs)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInventory_GetItemDefinitionProperty(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInventory_GetItemDefinitionProperty)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInventory_GetItemsByID(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInventory_GetItemsByID)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInventory_GetResultItemProperty(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInventory_GetResultItemProperty)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInventory_GetResultItems(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInventory_GetResultItems)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInventory_GetResultStatus(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInventory_GetResultStatus)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInventory_GetResultTimestamp(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInventory_GetResultTimestamp)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInventory_GrantPromoItems(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInventory_GrantPromoItems)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInventory_LoadItemDefinitions(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInventory_LoadItemDefinitions)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInventory_RequestEligiblePromoItemDefinitionsIDs(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInventory_RequestEligiblePromoItemDefinitionsIDs)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInventory_SendItemDropHeartbeat(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInventory_SendItemDropHeartbeat)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInventory_SerializeResult(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInventory_SerializeResult)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInventory_TradeItems(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInventory_TradeItems)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInventory_TransferItemQuantity(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInventory_TransferItemQuantity)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInventory_TriggerItemDrop(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInventory_TriggerItemDrop)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmakingServers_CancelQuery(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmakingServers_CancelQuery)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmakingServers_CancelServerQuery(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmakingServers_CancelServerQuery)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmakingServers_GetServerCount(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmakingServers_GetServerCount)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmakingServers_GetServerDetails(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmakingServers_GetServerDetails)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmakingServers_IsRefreshing(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmakingServers_IsRefreshing)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmakingServers_PingServer(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmakingServers_PingServer)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmakingServers_PlayerDetails(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmakingServers_PlayerDetails)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmakingServers_RefreshQuery(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmakingServers_RefreshQuery)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmakingServers_RefreshServer(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmakingServers_RefreshServer)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmakingServers_ReleaseRequest(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmakingServers_ReleaseRequest)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmakingServers_RequestFavoritesServerList(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmakingServers_RequestFavoritesServerList)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmakingServers_RequestFriendsServerList(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmakingServers_RequestFriendsServerList)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmakingServers_RequestHistoryServerList(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmakingServers_RequestHistoryServerList)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmakingServers_RequestInternetServerList(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmakingServers_RequestInternetServerList)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmakingServers_RequestLANServerList(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmakingServers_RequestLANServerList)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmakingServers_RequestSpectatorServerList(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmakingServers_RequestSpectatorServerList)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmakingServers_ServerRules(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmakingServers_ServerRules)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_AddFavoriteGame(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_AddFavoriteGame)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_AddRequestLobbyListCompatibleMembersFilter(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_AddRequestLobbyListCompatibleMembersFilter)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_AddRequestLobbyListDistanceFilter(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_AddRequestLobbyListDistanceFilter)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_AddRequestLobbyListFilterSlotsAvailable(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_AddRequestLobbyListFilterSlotsAvailable)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_AddRequestLobbyListNearValueFilter(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_AddRequestLobbyListNearValueFilter)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_AddRequestLobbyListNumericalFilter(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_AddRequestLobbyListNumericalFilter)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_AddRequestLobbyListResultCountFilter(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_AddRequestLobbyListResultCountFilter)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_AddRequestLobbyListStringFilter(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_AddRequestLobbyListStringFilter)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_CreateLobby(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_CreateLobby)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_DeleteLobbyData(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_DeleteLobbyData)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_GetFavoriteGame(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_GetFavoriteGame)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_GetFavoriteGameCount(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_GetFavoriteGameCount)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_GetLobbyByIndex(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_GetLobbyByIndex)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_GetLobbyChatEntry(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_GetLobbyChatEntry)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_GetLobbyData(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_GetLobbyData)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_GetLobbyDataByIndex(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_GetLobbyDataByIndex)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_GetLobbyDataCount(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_GetLobbyDataCount)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_GetLobbyGameServer(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_GetLobbyGameServer)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_GetLobbyMemberByIndex(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_GetLobbyMemberByIndex)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_GetLobbyMemberData(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_GetLobbyMemberData)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_GetLobbyMemberLimit(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_GetLobbyMemberLimit)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_GetLobbyOwner(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_GetLobbyOwner)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_GetNumLobbyMembers(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_GetNumLobbyMembers)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_InviteUserToLobby(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_InviteUserToLobby)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_JoinLobby(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_JoinLobby)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_LeaveLobby(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_LeaveLobby)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_RemoveFavoriteGame(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_RemoveFavoriteGame)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_RequestLobbyData(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_RequestLobbyData)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_RequestLobbyList(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_RequestLobbyList)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_SendLobbyChatMsg(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_SendLobbyChatMsg)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_SetLinkedLobby(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_SetLinkedLobby)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_SetLobbyData(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_SetLobbyData)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_SetLobbyGameServer(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_SetLobbyGameServer)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_SetLobbyJoinable(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_SetLobbyJoinable)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_SetLobbyMemberData(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_SetLobbyMemberData)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_SetLobbyMemberLimit(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_SetLobbyMemberLimit)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_SetLobbyOwner(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_SetLobbyOwner)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMatchmaking_SetLobbyType(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMatchmaking_SetLobbyType)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_BActivationSuccess(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_BActivationSuccess)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_BIsCurrentMusicRemote(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_BIsCurrentMusicRemote)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_CurrentEntryDidChange(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_CurrentEntryDidChange)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_CurrentEntryIsAvailable(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_CurrentEntryIsAvailable)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_CurrentEntryWillChange(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_CurrentEntryWillChange)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_DeregisterSteamMusicRemote(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_DeregisterSteamMusicRemote)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_EnableLooped(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_EnableLooped)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_EnablePlayNext(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_EnablePlayNext)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_EnablePlayPrevious(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_EnablePlayPrevious)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_EnablePlaylists(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_EnablePlaylists)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_EnableQueue(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_EnableQueue)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_EnableShuffled(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_EnableShuffled)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_PlaylistDidChange(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_PlaylistDidChange)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_PlaylistWillChange(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_PlaylistWillChange)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_QueueDidChange(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_QueueDidChange)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_QueueWillChange(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_QueueWillChange)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_RegisterSteamMusicRemote(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_RegisterSteamMusicRemote)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_ResetPlaylistEntries(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_ResetPlaylistEntries)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_ResetQueueEntries(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_ResetQueueEntries)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_SetCurrentPlaylistEntry(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_SetCurrentPlaylistEntry)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_SetCurrentQueueEntry(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_SetCurrentQueueEntry)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_SetDisplayName(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_SetDisplayName)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_SetPNGIcon_64x64(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_SetPNGIcon_64x64)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_SetPlaylistEntry(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_SetPlaylistEntry)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_SetQueueEntry(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_SetQueueEntry)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_UpdateCurrentEntryCoverArt(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_UpdateCurrentEntryCoverArt)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_UpdateCurrentEntryElapsedSeconds(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_UpdateCurrentEntryElapsedSeconds)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_UpdateCurrentEntryText(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_UpdateCurrentEntryText)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_UpdateLooped(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_UpdateLooped)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_UpdatePlaybackStatus(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_UpdatePlaybackStatus)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_UpdateShuffled(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_UpdateShuffled)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusicRemote_UpdateVolume(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusicRemote_UpdateVolume)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusic_BIsEnabled(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusic_BIsEnabled)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusic_BIsPlaying(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusic_BIsPlaying)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusic_GetPlaybackStatus(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusic_GetPlaybackStatus)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusic_GetVolume(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusic_GetVolume)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusic_Pause(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusic_Pause)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusic_Play(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusic_Play)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusic_PlayNext(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusic_PlayNext)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusic_PlayPrevious(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusic_PlayPrevious)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamMusic_SetVolume(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamMusic_SetVolume)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamNetworking_AcceptP2PSessionWithUser(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamNetworking_AcceptP2PSessionWithUser)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamNetworking_AllowP2PPacketRelay(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamNetworking_AllowP2PPacketRelay)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamNetworking_CloseP2PChannelWithUser(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamNetworking_CloseP2PChannelWithUser)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamNetworking_CloseP2PSessionWithUser(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamNetworking_CloseP2PSessionWithUser)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamNetworking_CreateConnectionSocket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamNetworking_CreateConnectionSocket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamNetworking_CreateListenSocket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamNetworking_CreateListenSocket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamNetworking_CreateP2PConnectionSocket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamNetworking_CreateP2PConnectionSocket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamNetworking_DestroyListenSocket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamNetworking_DestroyListenSocket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamNetworking_DestroySocket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamNetworking_DestroySocket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamNetworking_GetListenSocketInfo(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamNetworking_GetListenSocketInfo)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamNetworking_GetMaxPacketSize(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamNetworking_GetMaxPacketSize)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamNetworking_GetP2PSessionState(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamNetworking_GetP2PSessionState)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamNetworking_GetSocketConnectionType(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamNetworking_GetSocketConnectionType)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamNetworking_GetSocketInfo(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamNetworking_GetSocketInfo)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamNetworking_IsDataAvailable(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamNetworking_IsDataAvailable)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamNetworking_IsDataAvailableOnSocket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamNetworking_IsDataAvailableOnSocket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamNetworking_IsP2PPacketAvailable(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamNetworking_IsP2PPacketAvailable)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamNetworking_ReadP2PPacket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamNetworking_ReadP2PPacket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamNetworking_RetrieveData(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamNetworking_RetrieveData)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamNetworking_RetrieveDataFromSocket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamNetworking_RetrieveDataFromSocket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamNetworking_SendDataOnSocket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamNetworking_SendDataOnSocket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamNetworking_SendP2PPacket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamNetworking_SendP2PPacket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_CommitPublishedFileUpdate(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_CommitPublishedFileUpdate)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_CreatePublishedFileUpdateRequest(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_CreatePublishedFileUpdateRequest)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_DeletePublishedFile(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_DeletePublishedFile)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_EnumeratePublishedFilesByUserAction(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_EnumeratePublishedFilesByUserAction)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_EnumeratePublishedWorkshopFiles(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_EnumeratePublishedWorkshopFiles)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_EnumerateUserPublishedFiles(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_EnumerateUserPublishedFiles)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_EnumerateUserSharedWorkshopFiles(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_EnumerateUserSharedWorkshopFiles)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_EnumerateUserSubscribedFiles(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_EnumerateUserSubscribedFiles)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_FileDelete(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_FileDelete)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_FileExists(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_FileExists)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_FileForget(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_FileForget)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_FilePersisted(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_FilePersisted)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_FileRead(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_FileRead)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_FileReadAsync(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_FileReadAsync)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_FileReadAsyncComplete(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_FileReadAsyncComplete)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_FileShare(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_FileShare)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_FileWrite(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_FileWrite)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_FileWriteAsync(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_FileWriteAsync)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_FileWriteStreamCancel(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_FileWriteStreamCancel)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_FileWriteStreamClose(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_FileWriteStreamClose)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_FileWriteStreamOpen(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_FileWriteStreamOpen)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_FileWriteStreamWriteChunk(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_FileWriteStreamWriteChunk)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_GetCachedUGCCount(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_GetCachedUGCCount)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_GetCachedUGCHandle(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_GetCachedUGCHandle)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_GetFileCount(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_GetFileCount)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_GetFileNameAndSize(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_GetFileNameAndSize)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_GetFileSize(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_GetFileSize)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_GetFileTimestamp(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_GetFileTimestamp)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_GetPublishedFileDetails(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_GetPublishedFileDetails)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_GetPublishedItemVoteDetails(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_GetPublishedItemVoteDetails)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_GetQuota(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_GetQuota)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_GetSyncPlatforms(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_GetSyncPlatforms)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_GetUGCDetails(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_GetUGCDetails)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_GetUGCDownloadProgress(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_GetUGCDownloadProgress)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_GetUserPublishedItemVoteDetails(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_GetUserPublishedItemVoteDetails)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_IsCloudEnabledForAccount(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_IsCloudEnabledForAccount)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_IsCloudEnabledForApp(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_IsCloudEnabledForApp)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_PublishVideo(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_PublishVideo)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_PublishWorkshopFile(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_PublishWorkshopFile)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_SetCloudEnabledForApp(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_SetCloudEnabledForApp)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_SetSyncPlatforms(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_SetSyncPlatforms)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_SetUserPublishedFileAction(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_SetUserPublishedFileAction)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_SubscribePublishedFile(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_SubscribePublishedFile)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_UGCDownload(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_UGCDownload)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_UGCDownloadToLocation(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_UGCDownloadToLocation)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_UGCRead(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_UGCRead)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_UnsubscribePublishedFile(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_UnsubscribePublishedFile)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_UpdatePublishedFileDescription(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_UpdatePublishedFileDescription)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_UpdatePublishedFileFile(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_UpdatePublishedFileFile)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_UpdatePublishedFilePreviewFile(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_UpdatePublishedFilePreviewFile)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_UpdatePublishedFileSetChangeDescription(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_UpdatePublishedFileSetChangeDescription)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_UpdatePublishedFileTags(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_UpdatePublishedFileTags)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_UpdatePublishedFileTitle(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_UpdatePublishedFileTitle)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_UpdatePublishedFileVisibility(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_UpdatePublishedFileVisibility)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamRemoteStorage_UpdateUserPublishedItemVote(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamRemoteStorage_UpdateUserPublishedItemVote)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamScreenshots_AddScreenshotToLibrary(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamScreenshots_AddScreenshotToLibrary)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamScreenshots_AddVRScreenshotToLibrary(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamScreenshots_AddVRScreenshotToLibrary)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamScreenshots_HookScreenshots(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamScreenshots_HookScreenshots)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamScreenshots_IsScreenshotsHooked(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamScreenshots_IsScreenshotsHooked)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamScreenshots_SetLocation(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamScreenshots_SetLocation)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamScreenshots_TagPublishedFile(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamScreenshots_TagPublishedFile)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamScreenshots_TagUser(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamScreenshots_TagUser)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamScreenshots_TriggerScreenshot(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamScreenshots_TriggerScreenshot)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamScreenshots_WriteScreenshot(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamScreenshots_WriteScreenshot)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_AddDependency(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_AddDependency)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_AddExcludedTag(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_AddExcludedTag)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_AddItemKeyValueTag(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_AddItemKeyValueTag)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_AddItemPreviewFile(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_AddItemPreviewFile)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_AddItemPreviewVideo(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_AddItemPreviewVideo)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_AddItemToFavorites(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_AddItemToFavorites)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_AddRequiredKeyValueTag(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_AddRequiredKeyValueTag)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_AddRequiredTag(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_AddRequiredTag)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_BInitWorkshopForGameServer(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_BInitWorkshopForGameServer)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_CreateItem(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_CreateItem)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_CreateQueryAllUGCRequest(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_CreateQueryAllUGCRequest)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_CreateQueryUGCDetailsRequest(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_CreateQueryUGCDetailsRequest)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_CreateQueryUserUGCRequest(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_CreateQueryUserUGCRequest)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_DownloadItem(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_DownloadItem)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_GetItemDownloadInfo(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_GetItemDownloadInfo)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_GetItemInstallInfo(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_GetItemInstallInfo)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_GetItemState(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_GetItemState)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_GetItemUpdateProgress(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_GetItemUpdateProgress)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_GetNumSubscribedItems(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_GetNumSubscribedItems)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_GetQueryUGCAdditionalPreview(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_GetQueryUGCAdditionalPreview)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_GetQueryUGCChildren(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_GetQueryUGCChildren)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_GetQueryUGCKeyValueTag(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_GetQueryUGCKeyValueTag)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_GetQueryUGCMetadata(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_GetQueryUGCMetadata)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_GetQueryUGCNumAdditionalPreviews(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_GetQueryUGCNumAdditionalPreviews)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_GetQueryUGCNumKeyValueTags(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_GetQueryUGCNumKeyValueTags)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_GetQueryUGCPreviewURL(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_GetQueryUGCPreviewURL)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_GetQueryUGCResult(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_GetQueryUGCResult)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_GetQueryUGCStatistic(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_GetQueryUGCStatistic)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_GetSubscribedItems(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_GetSubscribedItems)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_GetUserItemVote(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_GetUserItemVote)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_ReleaseQueryUGCRequest(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_ReleaseQueryUGCRequest)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_RemoveDependency(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_RemoveDependency)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_RemoveItemFromFavorites(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_RemoveItemFromFavorites)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_RemoveItemKeyValueTags(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_RemoveItemKeyValueTags)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_RemoveItemPreview(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_RemoveItemPreview)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_RequestUGCDetails(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_RequestUGCDetails)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SendQueryUGCRequest(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SendQueryUGCRequest)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SetAllowCachedResponse(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SetAllowCachedResponse)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SetCloudFileNameFilter(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SetCloudFileNameFilter)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SetItemContent(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SetItemContent)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SetItemDescription(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SetItemDescription)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SetItemMetadata(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SetItemMetadata)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SetItemPreview(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SetItemPreview)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SetItemTags(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SetItemTags)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SetItemTitle(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SetItemTitle)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SetItemUpdateLanguage(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SetItemUpdateLanguage)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SetItemVisibility(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SetItemVisibility)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SetLanguage(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SetLanguage)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SetMatchAnyTag(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SetMatchAnyTag)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SetRankedByTrendDays(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SetRankedByTrendDays)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SetReturnAdditionalPreviews(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SetReturnAdditionalPreviews)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SetReturnChildren(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SetReturnChildren)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SetReturnKeyValueTags(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SetReturnKeyValueTags)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SetReturnLongDescription(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SetReturnLongDescription)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SetReturnMetadata(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SetReturnMetadata)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SetReturnOnlyIDs(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SetReturnOnlyIDs)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SetReturnPlaytimeStats(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SetReturnPlaytimeStats)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SetReturnTotalOnly(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SetReturnTotalOnly)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SetSearchText(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SetSearchText)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SetUserItemVote(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SetUserItemVote)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_StartItemUpdate(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_StartItemUpdate)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_StartPlaytimeTracking(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_StartPlaytimeTracking)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_StopPlaytimeTracking(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_StopPlaytimeTracking)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_StopPlaytimeTrackingForAllItems(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_StopPlaytimeTrackingForAllItems)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SubmitItemUpdate(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SubmitItemUpdate)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SubscribeItem(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SubscribeItem)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_SuspendDownloads(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_SuspendDownloads)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_UnsubscribeItem(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_UnsubscribeItem)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_UpdateItemPreviewFile(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_UpdateItemPreviewFile)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUGC_UpdateItemPreviewVideo(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUGC_UpdateItemPreviewVideo)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUnifiedMessages_GetMethodResponseData(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUnifiedMessages_GetMethodResponseData)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUnifiedMessages_GetMethodResponseInfo(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUnifiedMessages_GetMethodResponseInfo)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUnifiedMessages_ReleaseMethod(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUnifiedMessages_ReleaseMethod)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUnifiedMessages_SendMethod(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUnifiedMessages_SendMethod)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUnifiedMessages_SendNotification(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUnifiedMessages_SendNotification)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_AttachLeaderboardUGC(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_AttachLeaderboardUGC)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_ClearAchievement(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_ClearAchievement)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_DownloadLeaderboardEntries(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_DownloadLeaderboardEntries)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_DownloadLeaderboardEntriesForUsers(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_DownloadLeaderboardEntriesForUsers)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_FindLeaderboard(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_FindLeaderboard)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_FindOrCreateLeaderboard(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_FindOrCreateLeaderboard)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_GetAchievement(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_GetAchievement)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_GetAchievementAchievedPercent(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_GetAchievementAchievedPercent)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_GetAchievementAndUnlockTime(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_GetAchievementAndUnlockTime)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_GetAchievementDisplayAttribute(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_GetAchievementDisplayAttribute)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_GetAchievementIcon(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_GetAchievementIcon)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_GetAchievementName(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_GetAchievementName)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_GetDownloadedLeaderboardEntry(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_GetDownloadedLeaderboardEntry)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_GetGlobalStat(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_GetGlobalStat)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_GetGlobalStatHistory(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_GetGlobalStatHistory)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_GetGlobalStatHistory_(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_GetGlobalStatHistory_)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_GetGlobalStat_(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_GetGlobalStat_)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_GetLeaderboardDisplayType(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_GetLeaderboardDisplayType)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_GetLeaderboardEntryCount(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_GetLeaderboardEntryCount)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_GetLeaderboardName(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_GetLeaderboardName)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_GetLeaderboardSortMethod(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_GetLeaderboardSortMethod)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_GetMostAchievedAchievementInfo(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_GetMostAchievedAchievementInfo)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_GetNextMostAchievedAchievementInfo(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_GetNextMostAchievedAchievementInfo)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_GetNumAchievements(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_GetNumAchievements)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_GetNumberOfCurrentPlayers(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_GetNumberOfCurrentPlayers)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_GetStat(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_GetStat)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_GetStat_(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_GetStat_)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_GetUserAchievement(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_GetUserAchievement)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_GetUserAchievementAndUnlockTime(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_GetUserAchievementAndUnlockTime)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_GetUserStat(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_GetUserStat)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_GetUserStat_(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_GetUserStat_)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_IndicateAchievementProgress(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_IndicateAchievementProgress)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_RequestCurrentStats(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_RequestCurrentStats)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_RequestGlobalAchievementPercentages(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_RequestGlobalAchievementPercentages)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_RequestGlobalStats(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_RequestGlobalStats)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_RequestUserStats(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_RequestUserStats)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_ResetAllStats(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_ResetAllStats)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_SetAchievement(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_SetAchievement)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_SetStat(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_SetStat)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_SetStat_(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_SetStat_)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_StoreStats(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_StoreStats)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_UpdateAvgRateStat(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_UpdateAvgRateStat)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUserStats_UploadLeaderboardScore(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUserStats_UploadLeaderboardScore)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_AdvertiseGame(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_AdvertiseGame)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_BIsBehindNAT(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_BIsBehindNAT)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_BIsPhoneIdentifying(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_BIsPhoneIdentifying)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_BIsPhoneRequiringVerification(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_BIsPhoneRequiringVerification)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_BIsPhoneVerified(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_BIsPhoneVerified)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_BIsTwoFactorEnabled(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_BIsTwoFactorEnabled)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_BLoggedOn(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_BLoggedOn)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_BeginAuthSession(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_BeginAuthSession)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_CancelAuthTicket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_CancelAuthTicket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_DecompressVoice(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_DecompressVoice)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_EndAuthSession(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_EndAuthSession)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_GetAuthSessionTicket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_GetAuthSessionTicket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_GetAvailableVoice(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_GetAvailableVoice)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_GetEncryptedAppTicket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_GetEncryptedAppTicket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_GetGameBadgeLevel(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_GetGameBadgeLevel)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_GetHSteamUser(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_GetHSteamUser)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_GetPlayerSteamLevel(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_GetPlayerSteamLevel)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_GetSteamID(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_GetSteamID)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_GetUserDataFolder(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_GetUserDataFolder)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_GetVoice(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_GetVoice)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_GetVoiceOptimalSampleRate(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_GetVoiceOptimalSampleRate)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_InitiateGameConnection(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_InitiateGameConnection)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_RequestEncryptedAppTicket(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_RequestEncryptedAppTicket)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_RequestStoreAuthURL(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_RequestStoreAuthURL)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_StartVoiceRecording(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_StartVoiceRecording)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_StopVoiceRecording(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_StopVoiceRecording)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_TerminateGameConnection(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_TerminateGameConnection)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_TrackAppUsageEvent(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_TrackAppUsageEvent)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUser_UserHasLicenseForApp(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUser_UserHasLicenseForApp)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_BOverlayNeedsPresent(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_BOverlayNeedsPresent)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_CheckFileSignature(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_CheckFileSignature)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_GetAPICallFailureReason(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_GetAPICallFailureReason)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_GetAPICallResult(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_GetAPICallResult)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_GetAppID(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_GetAppID)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_GetCSERIPPort(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_GetCSERIPPort)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_GetConnectedUniverse(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_GetConnectedUniverse)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_GetCurrentBatteryPower(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_GetCurrentBatteryPower)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_GetEnteredGamepadTextInput(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_GetEnteredGamepadTextInput)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_GetEnteredGamepadTextLength(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_GetEnteredGamepadTextLength)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_GetIPCCallCount(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_GetIPCCallCount)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_GetIPCountry(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_GetIPCountry)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_GetImageRGBA(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_GetImageRGBA)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_GetImageSize(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_GetImageSize)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_GetSecondsSinceAppActive(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_GetSecondsSinceAppActive)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_GetSecondsSinceComputerActive(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_GetSecondsSinceComputerActive)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_GetServerRealTime(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_GetServerRealTime)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_GetSteamUILanguage(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_GetSteamUILanguage)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_IsAPICallCompleted(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_IsAPICallCompleted)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_IsOverlayEnabled(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_IsOverlayEnabled)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_IsSteamInBigPictureMode(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_IsSteamInBigPictureMode)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_IsSteamRunningInVR(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_IsSteamRunningInVR)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_IsSteamRunningOnSteamDeck(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_IsSteamRunningOnSteamDeck)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_InitFilterText(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_InitFilterText)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_FilterText(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_FilterText)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_GetIPv6ConnectivityState(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_GetIPv6ConnectivityState)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_SetGameLauncherMode(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_SetGameLauncherMode)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_DismissGamepadTextInput(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_DismissGamepadTextInput)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_ShowFloatingGamepadTextInput(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_ShowFloatingGamepadTextInput)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_IsSteamRunningOnSteamDeck(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_IsSteamRunningOnSteamDeck)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_InitFilterText(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_InitFilterText)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_FilterText(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_FilterText)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_GetIPv6ConnectivityState(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_GetIPv6ConnectivityState)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_SetGameLauncherMode(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_SetGameLauncherMode)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_DismissGamepadTextInput(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_DismissGamepadTextInput)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamGameServerUtils_ShowFloatingGamepadTextInput(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamGameServerUtils_ShowFloatingGamepadTextInput)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_IsVRHeadsetStreamingEnabled(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_IsVRHeadsetStreamingEnabled)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_SetOverlayNotificationInset(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_SetOverlayNotificationInset)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_SetOverlayNotificationPosition(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_SetOverlayNotificationPosition)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_SetVRHeadsetStreamingEnabled(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_SetVRHeadsetStreamingEnabled)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_SetWarningMessageHook(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_SetWarningMessageHook)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_ShowGamepadTextInput(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_ShowGamepadTextInput)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamUtils_StartVRDashboard(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamUtils_StartVRDashboard)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamVideo_GetOPFSettings(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamVideo_GetOPFSettings)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamVideo_GetOPFStringForApp(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamVideo_GetOPFStringForApp)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamVideo_GetVideoURL(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamVideo_GetVideoURL)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamVideo_IsBroadcasting(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamVideo_IsBroadcasting)(a, b, c, d, e, f); }

uintptr_t SteamAPI_ISteamClient_GetISteamGameSearch(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamGameSearch)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamParties(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamParties)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamRemotePlay(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamRemotePlay)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamTimeline(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamTimeline)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamInput(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamInput)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamParentalSettings(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamParentalSettings)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamNetworkingMessages(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamNetworkingMessages)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamNetworkingSockets(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamNetworkingSockets)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamNetworkingUtils(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamNetworkingUtils)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamClient_GetISteamGameCoordinator(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamClient_GetISteamGameCoordinator)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_Init(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_Init)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_Shutdown(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_Shutdown)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_RunFrame(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_RunFrame)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_GetConnectedControllers(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_GetConnectedControllers)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_GetControllerForGamepadIndex(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_GetControllerForGamepadIndex)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_GetGamepadIndexForController(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_GetGamepadIndexForController)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_GetInputTypeForHandle(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_GetInputTypeForHandle)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_TriggerVibration(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_TriggerVibration)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_TriggerVibrationExtended(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_TriggerVibrationExtended)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_GetStringForDigitalActionName(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_GetStringForDigitalActionName)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_GetStringForAnalogActionName(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_GetStringForAnalogActionName)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_BWaitForData(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_BWaitForData)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_BNewDataAvailable(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_BNewDataAvailable)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_GetActionSetHandle(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_GetActionSetHandle)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_ActivateActionSet(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_ActivateActionSet)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_GetCurrentActionSet(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_GetCurrentActionSet)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_ActivateActionSetLayer(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_ActivateActionSetLayer)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_DeactivateActionSetLayer(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_DeactivateActionSetLayer)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_DeactivateAllActionSetLayers(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_DeactivateAllActionSetLayers)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_GetActiveActionSetLayers(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_GetActiveActionSetLayers)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_GetDigitalActionHandle(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_GetDigitalActionHandle)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_GetAnalogActionHandle(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_GetAnalogActionHandle)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_StopAnalogActionMomentum(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_StopAnalogActionMomentum)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_GetMotionData(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_GetMotionData)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_TriggerHapticPulse(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_TriggerHapticPulse)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_TriggerRepeatedHapticPulse(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_TriggerRepeatedHapticPulse)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_TriggerSimpleHapticEvent(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_TriggerSimpleHapticEvent)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_SetLEDColor(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_SetLEDColor)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_Legacy_TriggerHapticPulse(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_Legacy_TriggerHapticPulse)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_Legacy_TriggerRepeatedHapticPulse(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_Legacy_TriggerRepeatedHapticPulse)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_ShowBindingPanel(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_ShowBindingPanel)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_GetStringForXboxOrigin(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_GetStringForXboxOrigin)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_GetStringForActionOrigin(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_GetStringForActionOrigin)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_TranslateActionOrigin(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_TranslateActionOrigin)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_GetDeviceBindingRevision(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_GetDeviceBindingRevision)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_GetRemotePlaySessionID(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_GetRemotePlaySessionID)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_GetSessionInputConfigurationSettings(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_GetSessionInputConfigurationSettings)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_SetDualSenseTriggerEffect(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_SetDualSenseTriggerEffect)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_SetInputActionManifestFilePath(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_SetInputActionManifestFilePath)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_GetDigitalActionData(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_GetDigitalActionData)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_GetAnalogActionData(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_GetAnalogActionData)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_GetActionOriginFromXboxOrigin(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_GetActionOriginFromXboxOrigin)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_GetGlyphPNGForActionOrigin(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_GetGlyphPNGForActionOrigin)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_GetGlyphSVGForActionOrigin(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_GetGlyphSVGForActionOrigin)(a, b, c, d, e, f); }
uintptr_t SteamAPI_ISteamInput_GetGlyphForActionOrigin_Legacy(void* self, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) { (void)self; return ((uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))&ISteamInput_GetGlyphForActionOrigin_Legacy)(a, b, c, d, e, f); }
}  // extern "C"
