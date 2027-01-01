// tiramisu/src/trt/bridge_eos.cpp
// Honest offline-safe Epic Online Services (EOSSDK-Win64/32-Shipping.dll)
// and GOG Galaxy (Galaxy64.dll / Galaxy.dll) runtime bridges.
//
// Contract (honest runtime, zero DRM/anti-cheat bypass):
//   - Lifecycle & Platform handles succeed cleanly (Init/Create/Tick/Release/Shutdown).
//   - CheckForLauncherAndRestart returns EOS_NoChange (24) so offline titles
//     continue booting instead of terminating to spawn the Epic launcher.
//   - NetworkStatus is EOS_NS_Offline (0); online Auth/Connect/Ecom callbacks
//     complete cleanly with EOS_NoConnection (1) — never fakes ownership.
//   - GetAntiCheatClientInterface returns NULL (anti-cheat is never faked).
#include "bridge_eos.h"
#include "thunk.h"
#include "trt.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

namespace {

// Official EOS_EResult values (EOS SDK 1.16 public header eos_result.h)
constexpr int EOS_Success = 0;
constexpr int EOS_NoConnection = 1;
constexpr int EOS_InvalidParameters = 10;
constexpr int EOS_NotConfigured = 17;
constexpr int EOS_NotFound = 18;
constexpr int EOS_NoChange = 24;
constexpr int EOS_AlreadyConfigured = 26;

enum eos_iface_kind : u32 {
  EOS_IF_PLATFORM = 1,
  EOS_IF_AUTH,
  EOS_IF_CONNECT,
  EOS_IF_ACHIEVEMENTS,
  EOS_IF_STATS,
  EOS_IF_FRIENDS,
  EOS_IF_USERINFO,
  EOS_IF_PRESENCE,
  EOS_IF_PLAYER_STORAGE,
  EOS_IF_TITLE_STORAGE,
  EOS_IF_UI,
  EOS_IF_ECOM,
  EOS_IF_LOBBY,
  EOS_IF_SESSIONS,
  EOS_IF_METRICS,
  EOS_IF_P2P,
  EOS_IF_LEADERBOARDS,
  EOS_IF_PROGRESSION,
  EOS_IF_REPORTS,
  EOS_IF_SANCTIONS,
  EOS_IF_RTC,
  EOS_IF_MODS,
  EOS_IF_KWS,
  EOS_IF_CUSTOM_INVITES,
  EOS_IF_INTEGRATED_PLATFORM,
};

struct eos_iface_handle {
  u32 magic;
  u32 kind;
};

struct eos_platform_obj {
  u32 magic;
  int network_status;
  int app_status;
  eos_iface_handle ifaces[32];
};

constexpr u32 k_eos_magic = 0x454F5331u;  // "EOS1"

std::atomic<bool> g_eos_initialized{false};
std::atomic<u64> g_eos_notify_seq{1};
std::atomic<bool> g_galaxy_initialized{false};
std::mutex g_eos_mu;

struct eos_pending_cb {
  void (TRT_GUEST_ABI *fn)(const void*);
  std::vector<u8> payload;
};
std::vector<eos_pending_cb> g_eos_cbs;

void enqueue_cb(void* fn_ptr, const void* payload, size_t payload_sz) {
  if (!fn_ptr || !payload || !payload_sz) return;
  eos_pending_cb item;
  item.fn = reinterpret_cast<void (TRT_GUEST_ABI*)(const void*)>(fn_ptr);
  item.payload.assign(static_cast<const u8*>(payload),
                      static_cast<const u8*>(payload) + payload_sz);
  std::lock_guard<std::mutex> lk(g_eos_mu);
  g_eos_cbs.push_back(std::move(item));
}

eos_platform_obj* check_platform(void* h) {
  if (!h) return nullptr;
  auto* p = static_cast<eos_platform_obj*>(h);
  return (p->magic == k_eos_magic) ? p : nullptr;
}

void* get_iface(void* h, eos_iface_kind kind) {
  eos_platform_obj* p = check_platform(h);
  if (!p || static_cast<size_t>(kind) >= 32u) return nullptr;
  return &p->ifaces[kind];
}

}  // namespace

extern "C" {

// A name for every EOS call that answers offline (defined below; the
// shared helpers need it, so it is declared here).
void eos_offline_named(const char* call, const char* answer);

// ---- EOS Core Lifecycle ----
int TRT_GUEST_ABI eos_Initialize(const void* options) {
  (void)options;
  if (g_eos_initialized.exchange(true)) return EOS_AlreadyConfigured;
  trt_core_log("eos: EOS_Initialize -> EOS_Success (offline-safe runtime)");
  return EOS_Success;
}

int TRT_GUEST_ABI eos_Shutdown(void) {
  std::lock_guard<std::mutex> lk(g_eos_mu);
  g_eos_cbs.clear();
  g_eos_initialized.store(false);
  return EOS_Success;
}

const char* TRT_GUEST_ABI eos_GetVersion(void) {
  return "1.16.3-tiramisu";
}

const char* TRT_GUEST_ABI eos_EResult_ToString(int result) {
  switch (result) {
    case EOS_Success: return "EOS_Success";
    case EOS_NoConnection: return "EOS_NoConnection";
    case EOS_InvalidParameters: return "EOS_InvalidParameters";
    case EOS_NotConfigured: return "EOS_NotConfigured";
    case EOS_NotFound: return "EOS_NotFound";
    case EOS_NoChange: return "EOS_NoChange";
    case EOS_AlreadyConfigured: return "EOS_AlreadyConfigured";
    default: return "EOS_UnexpectedError";
  }
}

int TRT_GUEST_ABI eos_EResult_IsOperationComplete(int result) {
  (void)result;
  return 1;
}

int TRT_GUEST_ABI eos_Logging_SetCallback(void* cb) {
  (void)cb;
  return EOS_Success;
}

int TRT_GUEST_ABI eos_Logging_SetLogLevel(int category, int level) {
  (void)category;
  (void)level;
  return EOS_Success;
}

// ---- EOS Platform ----
void* TRT_GUEST_ABI eos_Platform_Create(const void* options) {
  (void)options;
  auto* p = static_cast<eos_platform_obj*>(calloc(1, sizeof(eos_platform_obj)));
  if (!p) return nullptr;
  p->magic = k_eos_magic;
  p->network_status = 0;  // EOS_NS_Offline
  p->app_status = 3;      // EOS_AS_Foreground
  for (u32 i = 0; i < 32u; ++i) {
    p->ifaces[i].magic = k_eos_magic;
    p->ifaces[i].kind = i;
  }
  trt_core_log("eos: EOS_Platform_Create -> offline platform handle");
  return p;
}

void TRT_GUEST_ABI eos_Platform_Release(void* handle) {
  eos_platform_obj* p = check_platform(handle);
  if (!p) return;
  p->magic = 0;
  free(p);
}

void TRT_GUEST_ABI eos_Platform_Tick(void* handle) {
  (void)handle;
  std::vector<eos_pending_cb> ready;
  {
    std::lock_guard<std::mutex> lk(g_eos_mu);
    if (g_eos_cbs.empty()) return;
    ready.swap(g_eos_cbs);
  }
  for (const auto& cb : ready) {
    if (cb.fn && !cb.payload.empty()) cb.fn(cb.payload.data());
  }
}

int TRT_GUEST_ABI eos_Platform_CheckForLauncherAndRestart(void* handle) {
  (void)handle;
  return EOS_NoChange;  // Do NOT terminate the game to relaunch Epic launcher
}

int TRT_GUEST_ABI eos_Platform_SetNetworkStatus(void* handle, int status) {
  eos_platform_obj* p = check_platform(handle);
  if (!p) return EOS_InvalidParameters;
  p->network_status = status;
  return EOS_Success;
}

int TRT_GUEST_ABI eos_Platform_GetNetworkStatus(void* handle) {
  eos_platform_obj* p = check_platform(handle);
  return p ? p->network_status : 0;
}

int TRT_GUEST_ABI eos_Platform_SetApplicationStatus(void* handle, int status) {
  eos_platform_obj* p = check_platform(handle);
  if (!p) return EOS_InvalidParameters;
  p->app_status = status;
  return EOS_Success;
}

int TRT_GUEST_ABI eos_Platform_GetApplicationStatus(void* handle) {
  eos_platform_obj* p = check_platform(handle);
  return p ? p->app_status : 3;
}

int TRT_GUEST_ABI eos_Platform_GetActiveCountryCode(void* h, void* uid, char* out, int* len) {
  (void)h; (void)uid;
  if (!len) return EOS_InvalidParameters;
  if (out && *len >= 3) { memcpy(out, "US", 3); }
  *len = 3;
  return EOS_Success;
}

int TRT_GUEST_ABI eos_Platform_GetActiveLocaleCode(void* h, void* uid, char* out, int* len) {
  (void)h; (void)uid;
  if (!len) return EOS_InvalidParameters;
  if (out && *len >= 6) { memcpy(out, "en-US", 6); }
  *len = 6;
  return EOS_Success;
}

// ---- Platform Interface Getters ----
void* TRT_GUEST_ABI eos_Platform_GetAuthInterface(void* h) { return get_iface(h, EOS_IF_AUTH); }
void* TRT_GUEST_ABI eos_Platform_GetConnectInterface(void* h) { return get_iface(h, EOS_IF_CONNECT); }
void* TRT_GUEST_ABI eos_Platform_GetAchievementsInterface(void* h) { return get_iface(h, EOS_IF_ACHIEVEMENTS); }
void* TRT_GUEST_ABI eos_Platform_GetStatsInterface(void* h) { return get_iface(h, EOS_IF_STATS); }
void* TRT_GUEST_ABI eos_Platform_GetFriendsInterface(void* h) { return get_iface(h, EOS_IF_FRIENDS); }
void* TRT_GUEST_ABI eos_Platform_GetUserInfoInterface(void* h) { return get_iface(h, EOS_IF_USERINFO); }
void* TRT_GUEST_ABI eos_Platform_GetPresenceInterface(void* h) { return get_iface(h, EOS_IF_PRESENCE); }
void* TRT_GUEST_ABI eos_Platform_GetPlayerDataStorageInterface(void* h) { return get_iface(h, EOS_IF_PLAYER_STORAGE); }
void* TRT_GUEST_ABI eos_Platform_GetTitleStorageInterface(void* h) { return get_iface(h, EOS_IF_TITLE_STORAGE); }
void* TRT_GUEST_ABI eos_Platform_GetUIInterface(void* h) { return get_iface(h, EOS_IF_UI); }
void* TRT_GUEST_ABI eos_Platform_GetEcomInterface(void* h) { return get_iface(h, EOS_IF_ECOM); }
void* TRT_GUEST_ABI eos_Platform_GetLobbyInterface(void* h) { return get_iface(h, EOS_IF_LOBBY); }
void* TRT_GUEST_ABI eos_Platform_GetSessionsInterface(void* h) { return get_iface(h, EOS_IF_SESSIONS); }
void* TRT_GUEST_ABI eos_Platform_GetMetricsInterface(void* h) { return get_iface(h, EOS_IF_METRICS); }
void* TRT_GUEST_ABI eos_Platform_GetP2PInterface(void* h) { return get_iface(h, EOS_IF_P2P); }
void* TRT_GUEST_ABI eos_Platform_GetLeaderboardsInterface(void* h) { return get_iface(h, EOS_IF_LEADERBOARDS); }
void* TRT_GUEST_ABI eos_Platform_GetProgressionSnapshotInterface(void* h) { return get_iface(h, EOS_IF_PROGRESSION); }
void* TRT_GUEST_ABI eos_Platform_GetReportsInterface(void* h) { return get_iface(h, EOS_IF_REPORTS); }
void* TRT_GUEST_ABI eos_Platform_GetSanctionsInterface(void* h) { return get_iface(h, EOS_IF_SANCTIONS); }
void* TRT_GUEST_ABI eos_Platform_GetRTCInterface(void* h) { return get_iface(h, EOS_IF_RTC); }
void* TRT_GUEST_ABI eos_Platform_GetModsInterface(void* h) { return get_iface(h, EOS_IF_MODS); }
void* TRT_GUEST_ABI eos_Platform_GetKWSInterface(void* h) { return get_iface(h, EOS_IF_KWS); }
void* TRT_GUEST_ABI eos_Platform_GetCustomInvitesInterface(void* h) { return get_iface(h, EOS_IF_CUSTOM_INVITES); }
void* TRT_GUEST_ABI eos_Platform_GetIntegratedPlatformInterface(void* h) { return get_iface(h, EOS_IF_INTEGRATED_PLATFORM); }
void* TRT_GUEST_ABI eos_Platform_GetAntiCheatClientInterface(void* h) {
  (void)h;
  trt_core_log("eos: GetAntiCheatClientInterface -> NULL (anti-cheat not bypassed)");
  return nullptr;
}

// ---- Auth / Connect / Ecom / UI / Achievements (honest offline behavior) ----
struct eos_generic_cb_info {
  int result_code;
  int pad;
  void* client_data;
  void* account_id;
  void* extra[4];
};

void TRT_GUEST_ABI eos_Auth_Login(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Auth_Login", "EOS_NoConnection");
  (void)h; (void)opts;
  eos_generic_cb_info info{};
  info.result_code = EOS_NoConnection;
  info.client_data = client_data;
  enqueue_cb(cb, &info, sizeof(info));
}

int TRT_GUEST_ABI eos_Auth_GetLoggedInAccountsCount(void* h) { (void)h; return 0; }
void* TRT_GUEST_ABI eos_Auth_GetLoggedInAccountByIndex(void* h, int idx) { (void)h; (void)idx; return nullptr; }
int TRT_GUEST_ABI eos_Auth_GetLoginStatus(void* h, void* acc) { (void)h; (void)acc; return 0; }
u64 TRT_GUEST_ABI eos_Auth_AddNotifyLoginStatusChanged(void* h, const void* opts, void* cd, void* cb) {
  (void)h; (void)opts; (void)cd; (void)cb;
  return g_eos_notify_seq.fetch_add(1);
}
void TRT_GUEST_ABI eos_Auth_RemoveNotifyLoginStatusChanged(void* h, u64 id) { (void)h; (void)id; }

void TRT_GUEST_ABI eos_Connect_Login(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Connect_Login", "EOS_NoConnection");
  (void)h; (void)opts;
  eos_generic_cb_info info{};
  info.result_code = EOS_NoConnection;
  info.client_data = client_data;
  enqueue_cb(cb, &info, sizeof(info));
}
int TRT_GUEST_ABI eos_Connect_GetLoggedInUsersCount(void* h) { (void)h; return 0; }
void* TRT_GUEST_ABI eos_Connect_GetLoggedInUserByIndex(void* h, int idx) { (void)h; (void)idx; return nullptr; }
int TRT_GUEST_ABI eos_Connect_GetLoginStatus(void* h, void* uid) { (void)h; (void)uid; return 0; }
u64 TRT_GUEST_ABI eos_Connect_AddNotifyAuthExpiration(void* h, const void* opts, void* cd, void* cb) {
  (void)h; (void)opts; (void)cd; (void)cb;
  return g_eos_notify_seq.fetch_add(1);
}
void TRT_GUEST_ABI eos_Connect_RemoveNotifyAuthExpiration(void* h, u64 id) { (void)h; (void)id; }
u64 TRT_GUEST_ABI eos_Connect_AddNotifyLoginStatusChanged(void* h, const void* opts, void* cd, void* cb) {
  (void)h; (void)opts; (void)cd; (void)cb;
  return g_eos_notify_seq.fetch_add(1);
}
void TRT_GUEST_ABI eos_Connect_RemoveNotifyLoginStatusChanged(void* h, u64 id) { (void)h; (void)id; }

void TRT_GUEST_ABI eos_Ecom_QueryOwnership(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Ecom_QueryOwnership", "EOS_NoConnection");
  (void)h; (void)opts;
  eos_generic_cb_info info{};
  info.result_code = EOS_NoConnection;
  info.client_data = client_data;
  enqueue_cb(cb, &info, sizeof(info));
}

void TRT_GUEST_ABI eos_Achievements_QueryDefinitions(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Achievements_QueryDefinitions", "EOS_NoConnection");
  (void)h; (void)opts;
  eos_generic_cb_info info{};
  info.result_code = EOS_NoConnection;
  info.client_data = client_data;
  enqueue_cb(cb, &info, sizeof(info));
}
u32 TRT_GUEST_ABI eos_Achievements_GetAchievementDefinitionCount(void* h, const void* opts) {
  (void)h; (void)opts; return 0;
}

u64 TRT_GUEST_ABI eos_UI_AddNotifyDisplaySettingsUpdated(void* h, const void* opts, void* cd, void* cb) {
  (void)h; (void)opts; (void)cd; (void)cb;
  return g_eos_notify_seq.fetch_add(1);
}
void TRT_GUEST_ABI eos_UI_RemoveNotifyDisplaySettingsUpdated(void* h, u64 id) { (void)h; (void)id; }
int TRT_GUEST_ABI eos_UI_SetToggleFriendsKey(void* h, const void* opts) { (void)h; (void)opts; return EOS_Success; }
int TRT_GUEST_ABI eos_UI_SetDisplayPreference(void* h, const void* opts) { (void)h; (void)opts; return EOS_Success; }
int TRT_GUEST_ABI eos_UI_GetFriendsVisible(void* h, const void* opts) { (void)h; (void)opts; return 0; }

int TRT_GUEST_ABI eos_Metrics_BeginPlayerSession(void* h, const void* opts) { (void)h; (void)opts; return EOS_Success; }
int TRT_GUEST_ABI eos_Metrics_EndPlayerSession(void* h, const void* opts) { (void)h; (void)opts; return EOS_Success; }

int TRT_GUEST_ABI eos_EpicAccountId_IsValid(void* id) { return id ? 1 : 0; }
int TRT_GUEST_ABI eos_ProductUserId_IsValid(void* id) { return id ? 1 : 0; }
int TRT_GUEST_ABI eos_Id_ToString(void* id, char* out, int* len) {
  if (!id || !len) return EOS_InvalidParameters;
  if (out && *len > 0) out[0] = '\0';
  *len = 1;
  return EOS_Success;
}
void* TRT_GUEST_ABI eos_Id_FromString(const char* str) { (void)str; return nullptr; }

int TRT_GUEST_ABI eos_ByteArray_ToString(const u8* bytes, u32 len, char* out, u32* out_len) {
  if (!out_len) return EOS_InvalidParameters;
  const u32 need = len * 2u + 1u;
  if (!out || *out_len < need) {
    *out_len = need;
    return EOS_InvalidParameters;
  }
  static const char k_hex[] = "0123456789abcdef";
  for (u32 i = 0; i < len; ++i) {
    out[i * 2u] = k_hex[(bytes[i] >> 4) & 0x0F];
    out[i * 2u + 1u] = k_hex[bytes[i] & 0x0F];
  }
  out[len * 2u] = '\0';
  *out_len = need;
  return EOS_Success;
}

// ---- EOS missing families: honest offline surface ----
// Lobby/Sessions/P2P/RTC/Stats/Leaderboards/Storage/Presence/Friends/
// Sanctions/Reports/Mods/CustomInvites/ProgressionSnapshot/KWS plus the
// Auth/Connect/Ecom/Achievements/UI remainders. There is no Epic backend
// and no title credentials here, so nothing below fakes online success:
//   - async ops queue their completion callback (drained on Platform_Tick,
//     same as Auth/Connect) with EOS_NoConnection in the standard
//     {ResultCode, ClientData, ...} callback-info layout;
//   - sync backend ops return EOS_NoConnection; cached-data Copy* returns
//     EOS_NotFound with *out = NULL; counts are 0; id getters are NULL;
//   - notify registrations return an id and simply never fire offline;
//   - local modification/search objects (which the real SDK also creates
//     without a network) are real magic-checked handles and their setters
//     accept local configuration, but the terminal async op that would
//     publish them (Create/Update/Join/Find/SetPresence) still fails with
//     EOS_NoConnection, so no lobby/session/presence is ever claimed.
// Anti-cheat is NOT SUPPORTED, plainly: GetAntiCheatClientInterface above
// returns NULL and no EOS_AntiCheatClient_* exports are registered at all.

void TRT_GUEST_ABI eos_async_fail(void* h, const void* opts, void* client_data,
                                 void* cb) {
  (void)h; (void)opts;
  eos_generic_cb_info info{};
  info.result_code = EOS_NoConnection;
  info.client_data = client_data;
  enqueue_cb(cb, &info, sizeof(info));
}

u64 TRT_GUEST_ABI eos_notify_add(void* h, const void* opts, void* cd, void* cb) {
  (void)h; (void)opts; (void)cd; (void)cb;
  return g_eos_notify_seq.fetch_add(1);
}

void TRT_GUEST_ABI eos_notify_remove(void* h, u64 id) { (void)h; (void)id; }

u32 TRT_GUEST_ABI eos_count2(void* h, const void* opts) {
  (void)h; (void)opts;
  return 0;
}

void* TRT_GUEST_ABI eos_null2(void* h, const void* opts) {
  (void)h; (void)opts;
  return nullptr;
}

int TRT_GUEST_ABI eos_bool2(void* h, const void* opts) {
  (void)h; (void)opts;
  return 0;
}

int TRT_GUEST_ABI eos_copy_fail3(void* h, const void* opts, void** out) {
  (void)h; (void)opts;
  if (!out) return EOS_InvalidParameters;
  *out = nullptr;
  return EOS_NotFound;  // nothing is cached while offline
}

void TRT_GUEST_ABI eos_release_noop1(void* p) {
  // Info objects are only handed out by a successful Copy*, which never
  // happens offline; releasing one is a no-op rather than a free of a
  // pointer we did not allocate.
  (void)p;
}


// A name for every EOS call that has no backend: the export, the answer it
// got, and why. Nothing here claims a signed-in user.
void eos_offline_named(const char* call, const char* answer) {
  char line[192];
  snprintf(line, sizeof(line), "eos: %s offline (no user) -> %s", call,
           answer);
  trt_core_log(line);
}

// The shared failure helpers, declared here because the named wrappers
// below are defined before eos_sync_fail2's definition.
void TRT_GUEST_ABI eos_async_fail(void* h, const void* opts, void* client_data,
                                  void* cb);
int TRT_GUEST_ABI eos_sync_fail2(void* h, const void* opts);
int TRT_GUEST_ABI eos_copy_fail3(void* h, const void* opts, void** out);
u32 TRT_GUEST_ABI eos_count2(void* h, const void* opts);
void* TRT_GUEST_ABI eos_null2(void* h, const void* opts);
int TRT_GUEST_ABI eos_bool2(void* h, const void* opts);

static void TRT_GUEST_ABI eos_named_EOS_Auth_Logout(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Auth_Logout", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static int TRT_GUEST_ABI eos_named_EOS_Auth_CopyUserAuthToken(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_Auth_CopyUserAuthToken", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static void TRT_GUEST_ABI eos_named_EOS_Auth_VerifyUserAuth(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Auth_VerifyUserAuth", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Auth_QueryIdToken(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Auth_QueryIdToken", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static int TRT_GUEST_ABI eos_named_EOS_Auth_CopyIdToken(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_Auth_CopyIdToken", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static void TRT_GUEST_ABI eos_named_EOS_Auth_DeletePersistentAuth(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Auth_DeletePersistentAuth", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Auth_LinkAccount(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Auth_LinkAccount", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Connect_CreateUser(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Connect_CreateUser", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Connect_LinkAccount(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Connect_LinkAccount", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Connect_UnlinkAccount(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Connect_UnlinkAccount", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Connect_CreateDeviceId(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Connect_CreateDeviceId", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Connect_DeleteDeviceId(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Connect_DeleteDeviceId", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Connect_QueryExternalAccountMappings(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Connect_QueryExternalAccountMappings", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void* TRT_GUEST_ABI eos_named_EOS_Connect_GetExternalAccountMappings(void* h, const void* opts) {
  eos_offline_named("EOS_Connect_GetExternalAccountMappings", "NULL");
  return eos_null2(h, opts);
}

static void TRT_GUEST_ABI eos_named_EOS_Connect_QueryProductUserIdMappings(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Connect_QueryProductUserIdMappings", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static u32 TRT_GUEST_ABI eos_named_EOS_Connect_GetProductUserExternalAccountCount(void* h, const void* opts) {
  eos_offline_named("EOS_Connect_GetProductUserExternalAccountCount", "0");
  return eos_count2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_Connect_CopyProductUserExternalAccountByIndex(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_Connect_CopyProductUserExternalAccountByIndex", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static int TRT_GUEST_ABI eos_named_EOS_Connect_CopyProductUserInfo(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_Connect_CopyProductUserInfo", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static void TRT_GUEST_ABI eos_named_EOS_Ecom_QueryEntitlements(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Ecom_QueryEntitlements", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static u32 TRT_GUEST_ABI eos_named_EOS_Ecom_GetEntitlementsCount(void* h, const void* opts) {
  eos_offline_named("EOS_Ecom_GetEntitlementsCount", "0");
  return eos_count2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_Ecom_CopyEntitlementByIndex(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_Ecom_CopyEntitlementByIndex", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static int TRT_GUEST_ABI eos_named_EOS_Ecom_CopyEntitlementById(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_Ecom_CopyEntitlementById", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static void TRT_GUEST_ABI eos_named_EOS_Ecom_QueryEntitlementToken(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Ecom_QueryEntitlementToken", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Ecom_RedeemEntitlements(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Ecom_RedeemEntitlements", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Ecom_QueryOffers(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Ecom_QueryOffers", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static u32 TRT_GUEST_ABI eos_named_EOS_Ecom_GetOfferCount(void* h, const void* opts) {
  eos_offline_named("EOS_Ecom_GetOfferCount", "0");
  return eos_count2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_Ecom_CopyOfferByIndex(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_Ecom_CopyOfferByIndex", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static int TRT_GUEST_ABI eos_named_EOS_Ecom_CopyOfferById(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_Ecom_CopyOfferById", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static u32 TRT_GUEST_ABI eos_named_EOS_Ecom_GetOfferItemCount(void* h, const void* opts) {
  eos_offline_named("EOS_Ecom_GetOfferItemCount", "0");
  return eos_count2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_Ecom_CopyOfferItemByIndex(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_Ecom_CopyOfferItemByIndex", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static void TRT_GUEST_ABI eos_named_EOS_Ecom_Checkout(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Ecom_Checkout", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static int TRT_GUEST_ABI eos_named_EOS_Ecom_CopyTransactionById(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_Ecom_CopyTransactionById", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static u32 TRT_GUEST_ABI eos_named_EOS_Ecom_Transaction_GetEntitlementsCount(void* h, const void* opts) {
  eos_offline_named("EOS_Ecom_Transaction_GetEntitlementsCount", "0");
  return eos_count2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_Ecom_Transaction_CopyEntitlementByIndex(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_Ecom_Transaction_CopyEntitlementByIndex", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static void TRT_GUEST_ABI eos_named_EOS_Ecom_QueryOwnershipToken(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Ecom_QueryOwnershipToken", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Achievements_QueryPlayerAchievements(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Achievements_QueryPlayerAchievements", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Achievements_UnlockAchievements(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Achievements_UnlockAchievements", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static int TRT_GUEST_ABI eos_named_EOS_Achievements_CopyAchievementDefinitionV2ByIndex(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_Achievements_CopyAchievementDefinitionV2ByIndex", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static int TRT_GUEST_ABI eos_named_EOS_Achievements_CopyAchievementDefinitionV2ByAchievementId(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_Achievements_CopyAchievementDefinitionV2ByAchievementId", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static u32 TRT_GUEST_ABI eos_named_EOS_Achievements_GetPlayerAchievementCount(void* h, const void* opts) {
  eos_offline_named("EOS_Achievements_GetPlayerAchievementCount", "0");
  return eos_count2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_Achievements_CopyPlayerAchievementByIndex(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_Achievements_CopyPlayerAchievementByIndex", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static void TRT_GUEST_ABI eos_named_EOS_Stats_IngestStat(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Stats_IngestStat", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Stats_QueryStats(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Stats_QueryStats", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static u32 TRT_GUEST_ABI eos_named_EOS_Stats_GetStatsCount(void* h, const void* opts) {
  eos_offline_named("EOS_Stats_GetStatsCount", "0");
  return eos_count2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_Stats_CopyStatByIndex(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_Stats_CopyStatByIndex", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static int TRT_GUEST_ABI eos_named_EOS_Stats_CopyStatByName(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_Stats_CopyStatByName", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static void TRT_GUEST_ABI eos_named_EOS_Leaderboards_QueryLeaderboardDefinitions(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Leaderboards_QueryLeaderboardDefinitions", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static u32 TRT_GUEST_ABI eos_named_EOS_Leaderboards_GetLeaderboardDefinitionCount(void* h, const void* opts) {
  eos_offline_named("EOS_Leaderboards_GetLeaderboardDefinitionCount", "0");
  return eos_count2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_Leaderboards_CopyLeaderboardDefinitionByIndex(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_Leaderboards_CopyLeaderboardDefinitionByIndex", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static void TRT_GUEST_ABI eos_named_EOS_Leaderboards_QueryLeaderboardRanks(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Leaderboards_QueryLeaderboardRanks", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static u32 TRT_GUEST_ABI eos_named_EOS_Leaderboards_GetLeaderboardRecordCount(void* h, const void* opts) {
  eos_offline_named("EOS_Leaderboards_GetLeaderboardRecordCount", "0");
  return eos_count2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_Leaderboards_CopyLeaderboardRecordByIndex(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_Leaderboards_CopyLeaderboardRecordByIndex", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static int TRT_GUEST_ABI eos_named_EOS_Leaderboards_CopyLeaderboardRecordByUserId(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_Leaderboards_CopyLeaderboardRecordByUserId", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static void TRT_GUEST_ABI eos_named_EOS_Leaderboards_QueryLeaderboardUserScores(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Leaderboards_QueryLeaderboardUserScores", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static u32 TRT_GUEST_ABI eos_named_EOS_Leaderboards_GetLeaderboardUserScoreCount(void* h, const void* opts) {
  eos_offline_named("EOS_Leaderboards_GetLeaderboardUserScoreCount", "0");
  return eos_count2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_Leaderboards_CopyLeaderboardUserScoreByIndex(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_Leaderboards_CopyLeaderboardUserScoreByIndex", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static void TRT_GUEST_ABI eos_named_EOS_Friends_QueryFriends(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Friends_QueryFriends", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static u32 TRT_GUEST_ABI eos_named_EOS_Friends_GetFriendsCount(void* h, const void* opts) {
  eos_offline_named("EOS_Friends_GetFriendsCount", "0");
  return eos_count2(h, opts);
}

static void* TRT_GUEST_ABI eos_named_EOS_Friends_GetFriendAtIndex(void* h, const void* opts) {
  eos_offline_named("EOS_Friends_GetFriendAtIndex", "NULL");
  return eos_null2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_Friends_GetStatus(void* h, const void* opts) {
  eos_offline_named("EOS_Friends_GetStatus", "0");
  return eos_bool2(h, opts);
}

static void TRT_GUEST_ABI eos_named_EOS_Friends_SendInvite(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Friends_SendInvite", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Friends_AcceptInvite(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Friends_AcceptInvite", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Friends_RejectInvite(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Friends_RejectInvite", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_UserInfo_QueryUserInfo(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_UserInfo_QueryUserInfo", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static int TRT_GUEST_ABI eos_named_EOS_UserInfo_CopyUserInfo(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_UserInfo_CopyUserInfo", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static void TRT_GUEST_ABI eos_named_EOS_UserInfo_QueryUserInfoByDisplayName(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_UserInfo_QueryUserInfoByDisplayName", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static u32 TRT_GUEST_ABI eos_named_EOS_UserInfo_GetUserInfoCount(void* h, const void* opts) {
  eos_offline_named("EOS_UserInfo_GetUserInfoCount", "0");
  return eos_count2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_UserInfo_CopyUserInfoByIndex(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_UserInfo_CopyUserInfoByIndex", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static int TRT_GUEST_ABI eos_named_EOS_UserInfo_CopyBestDisplayName(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_UserInfo_CopyBestDisplayName", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static void TRT_GUEST_ABI eos_named_EOS_Presence_QueryPresence(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Presence_QueryPresence", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static int TRT_GUEST_ABI eos_named_EOS_Presence_HasPresence(void* h, const void* opts) {
  eos_offline_named("EOS_Presence_HasPresence", "0");
  return eos_bool2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_Presence_CopyPresence(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_Presence_CopyPresence", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static void TRT_GUEST_ABI eos_named_EOS_Presence_SetPresence(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Presence_SetPresence", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_PlayerDataStorage_QueryFileList(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_PlayerDataStorage_QueryFileList", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static u32 TRT_GUEST_ABI eos_named_EOS_PlayerDataStorage_GetFileMetadataCount(void* h, const void* opts) {
  eos_offline_named("EOS_PlayerDataStorage_GetFileMetadataCount", "0");
  return eos_count2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_PlayerDataStorage_CopyFileMetadataAtIndex(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_PlayerDataStorage_CopyFileMetadataAtIndex", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static int TRT_GUEST_ABI eos_named_EOS_PlayerDataStorage_CopyFileMetadataByFilename(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_PlayerDataStorage_CopyFileMetadataByFilename", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static void TRT_GUEST_ABI eos_named_EOS_PlayerDataStorage_ReadFile(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_PlayerDataStorage_ReadFile", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_PlayerDataStorage_WriteFile(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_PlayerDataStorage_WriteFile", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_PlayerDataStorage_DuplicateFile(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_PlayerDataStorage_DuplicateFile", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_PlayerDataStorage_DeleteFile(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_PlayerDataStorage_DeleteFile", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_TitleStorage_QueryFileList(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_TitleStorage_QueryFileList", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static u32 TRT_GUEST_ABI eos_named_EOS_TitleStorage_GetFileMetadataCount(void* h, const void* opts) {
  eos_offline_named("EOS_TitleStorage_GetFileMetadataCount", "0");
  return eos_count2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_TitleStorage_CopyFileMetadataAtIndex(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_TitleStorage_CopyFileMetadataAtIndex", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static int TRT_GUEST_ABI eos_named_EOS_TitleStorage_CopyFileMetadataByFilename(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_TitleStorage_CopyFileMetadataByFilename", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static void TRT_GUEST_ABI eos_named_EOS_TitleStorage_ReadFile(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_TitleStorage_ReadFile", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_TitleStorage_DeleteCache(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_TitleStorage_DeleteCache", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Lobby_CreateLobby(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Lobby_CreateLobby", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Lobby_DestroyLobby(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Lobby_DestroyLobby", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Lobby_JoinLobby(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Lobby_JoinLobby", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Lobby_LeaveLobby(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Lobby_LeaveLobby", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Lobby_UpdateLobby(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Lobby_UpdateLobby", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Lobby_PromoteMember(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Lobby_PromoteMember", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Lobby_KickMember(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Lobby_KickMember", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Lobby_HardMuteMember(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Lobby_HardMuteMember", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static int TRT_GUEST_ABI eos_named_EOS_Lobby_CopyLobbyDetailsHandle(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_Lobby_CopyLobbyDetailsHandle", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static int TRT_GUEST_ABI eos_named_EOS_Lobby_IsRTCRoomConnected(void* h, const void* opts) {
  eos_offline_named("EOS_Lobby_IsRTCRoomConnected", "0");
  return eos_bool2(h, opts);
}

static void TRT_GUEST_ABI eos_named_EOS_LobbySearch_Find(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_LobbySearch_Find", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static u32 TRT_GUEST_ABI eos_named_EOS_LobbySearch_GetSearchResultCount(void* h, const void* opts) {
  eos_offline_named("EOS_LobbySearch_GetSearchResultCount", "0");
  return eos_count2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_LobbySearch_CopySearchResultByIndex(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_LobbySearch_CopySearchResultByIndex", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static int TRT_GUEST_ABI eos_named_EOS_LobbyDetails_CopyInfo(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_LobbyDetails_CopyInfo", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static u32 TRT_GUEST_ABI eos_named_EOS_LobbyDetails_GetMemberCount(void* h, const void* opts) {
  eos_offline_named("EOS_LobbyDetails_GetMemberCount", "0");
  return eos_count2(h, opts);
}

static void* TRT_GUEST_ABI eos_named_EOS_LobbyDetails_GetMemberByIndex(void* h, const void* opts) {
  eos_offline_named("EOS_LobbyDetails_GetMemberByIndex", "NULL");
  return eos_null2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_LobbyDetails_CopyMemberInfo(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_LobbyDetails_CopyMemberInfo", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static void* TRT_GUEST_ABI eos_named_EOS_LobbyDetails_GetLobbyOwner(void* h, const void* opts) {
  eos_offline_named("EOS_LobbyDetails_GetLobbyOwner", "NULL");
  return eos_null2(h, opts);
}

static u32 TRT_GUEST_ABI eos_named_EOS_LobbyDetails_GetAttributeCount(void* h, const void* opts) {
  eos_offline_named("EOS_LobbyDetails_GetAttributeCount", "0");
  return eos_count2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_LobbyDetails_CopyAttributeByIndex(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_LobbyDetails_CopyAttributeByIndex", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static int TRT_GUEST_ABI eos_named_EOS_LobbyDetails_CopyAttributeByKey(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_LobbyDetails_CopyAttributeByKey", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static u32 TRT_GUEST_ABI eos_named_EOS_LobbyDetails_GetMemberAttributeCount(void* h, const void* opts) {
  eos_offline_named("EOS_LobbyDetails_GetMemberAttributeCount", "0");
  return eos_count2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_LobbyDetails_CopyMemberAttributeByIndex(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_LobbyDetails_CopyMemberAttributeByIndex", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static int TRT_GUEST_ABI eos_named_EOS_LobbyDetails_CopyMemberAttributeByKey(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_LobbyDetails_CopyMemberAttributeByKey", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static void TRT_GUEST_ABI eos_named_EOS_Sessions_UpdateSession(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Sessions_UpdateSession", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Sessions_DestroySession(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Sessions_DestroySession", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Sessions_JoinSession(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Sessions_JoinSession", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Sessions_StartSession(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Sessions_StartSession", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Sessions_EndSession(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Sessions_EndSession", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Sessions_RegisterPlayers(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Sessions_RegisterPlayers", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Sessions_UnregisterPlayers(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Sessions_UnregisterPlayers", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static int TRT_GUEST_ABI eos_named_EOS_Sessions_CopyActiveSessionHandle(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_Sessions_CopyActiveSessionHandle", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static int TRT_GUEST_ABI eos_named_EOS_Sessions_DumpSessionState(void* h, const void* opts) {
  eos_offline_named("EOS_Sessions_DumpSessionState", "EOS_NoConnection");
  return eos_sync_fail2(h, opts);
}

static void TRT_GUEST_ABI eos_named_EOS_SessionSearch_Find(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_SessionSearch_Find", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static u32 TRT_GUEST_ABI eos_named_EOS_SessionSearch_GetSearchResultCount(void* h, const void* opts) {
  eos_offline_named("EOS_SessionSearch_GetSearchResultCount", "0");
  return eos_count2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_SessionSearch_CopySearchResultByIndex(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_SessionSearch_CopySearchResultByIndex", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static int TRT_GUEST_ABI eos_named_EOS_SessionDetails_CopyInfo(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_SessionDetails_CopyInfo", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static u32 TRT_GUEST_ABI eos_named_EOS_SessionDetails_GetSessionAttributeCount(void* h, const void* opts) {
  eos_offline_named("EOS_SessionDetails_GetSessionAttributeCount", "0");
  return eos_count2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_SessionDetails_CopySessionAttributeByIndex(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_SessionDetails_CopySessionAttributeByIndex", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static int TRT_GUEST_ABI eos_named_EOS_SessionDetails_CopySessionAttributeByKey(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_SessionDetails_CopySessionAttributeByKey", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static int TRT_GUEST_ABI eos_named_EOS_ActiveSession_CopyInfo(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_ActiveSession_CopyInfo", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static u32 TRT_GUEST_ABI eos_named_EOS_ActiveSession_GetRegisteredPlayerCount(void* h, const void* opts) {
  eos_offline_named("EOS_ActiveSession_GetRegisteredPlayerCount", "0");
  return eos_count2(h, opts);
}

static void* TRT_GUEST_ABI eos_named_EOS_ActiveSession_GetRegisteredPlayerByIndex(void* h, const void* opts) {
  eos_offline_named("EOS_ActiveSession_GetRegisteredPlayerByIndex", "NULL");
  return eos_null2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_P2P_SendPacket(void* h, const void* opts) {
  eos_offline_named("EOS_P2P_SendPacket", "EOS_NoConnection");
  return eos_sync_fail2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_P2P_AcceptConnection(void* h, const void* opts) {
  eos_offline_named("EOS_P2P_AcceptConnection", "EOS_NoConnection");
  return eos_sync_fail2(h, opts);
}

static void TRT_GUEST_ABI eos_named_EOS_P2P_QueryNATType(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_P2P_QueryNATType", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_RTC_JoinRoom(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_RTC_JoinRoom", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_RTC_LeaveRoom(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_RTC_LeaveRoom", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_RTC_BlockParticipant(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_RTC_BlockParticipant", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_RTCAudio_UpdateReceiving(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_RTCAudio_UpdateReceiving", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_RTCAudio_UpdateSending(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_RTCAudio_UpdateSending", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_RTCAudio_QueryInputDevicesInfo(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_RTCAudio_QueryInputDevicesInfo", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static u32 TRT_GUEST_ABI eos_named_EOS_RTCAudio_GetInputDevicesCount(void* h, const void* opts) {
  eos_offline_named("EOS_RTCAudio_GetInputDevicesCount", "0");
  return eos_count2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_RTCAudio_CopyInputDeviceInformationByIndex(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_RTCAudio_CopyInputDeviceInformationByIndex", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static void TRT_GUEST_ABI eos_named_EOS_RTCAudio_QueryOutputDevicesInfo(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_RTCAudio_QueryOutputDevicesInfo", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static u32 TRT_GUEST_ABI eos_named_EOS_RTCAudio_GetOutputDevicesCount(void* h, const void* opts) {
  eos_offline_named("EOS_RTCAudio_GetOutputDevicesCount", "0");
  return eos_count2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_RTCAudio_CopyOutputDeviceInformationByIndex(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_RTCAudio_CopyOutputDeviceInformationByIndex", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static void TRT_GUEST_ABI eos_named_EOS_RTCData_SendData(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_RTCData_SendData", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Sanctions_QueryActivePlayerSanctions(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Sanctions_QueryActivePlayerSanctions", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static u32 TRT_GUEST_ABI eos_named_EOS_Sanctions_GetPlayerSanctionCount(void* h, const void* opts) {
  eos_offline_named("EOS_Sanctions_GetPlayerSanctionCount", "0");
  return eos_count2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_Sanctions_CopyPlayerSanctionByIndex(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_Sanctions_CopyPlayerSanctionByIndex", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static void TRT_GUEST_ABI eos_named_EOS_Sanctions_CreatePlayerSanctionAppeal(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Sanctions_CreatePlayerSanctionAppeal", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Reports_SendPlayerBehaviorReport(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Reports_SendPlayerBehaviorReport", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Mods_EnumerateMods(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Mods_EnumerateMods", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static int TRT_GUEST_ABI eos_named_EOS_Mods_CopyModInfo(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_Mods_CopyModInfo", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static void TRT_GUEST_ABI eos_named_EOS_Mods_InstallMod(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Mods_InstallMod", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Mods_UninstallMod(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Mods_UninstallMod", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_Mods_UpdateMod(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_Mods_UpdateMod", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_CustomInvites_SendCustomInvite(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_CustomInvites_SendCustomInvite", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static int TRT_GUEST_ABI eos_named_EOS_CustomInvites_FinalizeInvite(void* h, const void* opts) {
  eos_offline_named("EOS_CustomInvites_FinalizeInvite", "EOS_NoConnection");
  return eos_sync_fail2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_CustomInvites_RejectInvite(void* h, const void* opts) {
  eos_offline_named("EOS_CustomInvites_RejectInvite", "EOS_NoConnection");
  return eos_sync_fail2(h, opts);
}

static void TRT_GUEST_ABI eos_named_EOS_ProgressionSnapshot_BeginSnapshot(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_ProgressionSnapshot_BeginSnapshot", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static int TRT_GUEST_ABI eos_named_EOS_ProgressionSnapshot_AddProgression(void* h, const void* opts) {
  eos_offline_named("EOS_ProgressionSnapshot_AddProgression", "EOS_NoConnection");
  return eos_sync_fail2(h, opts);
}

static void TRT_GUEST_ABI eos_named_EOS_ProgressionSnapshot_SubmitSnapshot(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_ProgressionSnapshot_SubmitSnapshot", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_ProgressionSnapshot_DeleteSnapshot(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_ProgressionSnapshot_DeleteSnapshot", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_KWS_QueryAgeGate(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_KWS_QueryAgeGate", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_KWS_RequestPermissions(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_KWS_RequestPermissions", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static u32 TRT_GUEST_ABI eos_named_EOS_KWS_GetPermissionsCount(void* h, const void* opts) {
  eos_offline_named("EOS_KWS_GetPermissionsCount", "0");
  return eos_count2(h, opts);
}

static int TRT_GUEST_ABI eos_named_EOS_KWS_CopyPermissionByKey(void* h, const void* opts, void** out) {
  eos_offline_named("EOS_KWS_CopyPermissionByKey", "EOS_NotFound");
  return eos_copy_fail3(h, opts, out);
}

static void TRT_GUEST_ABI eos_named_EOS_KWS_CreateUser(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_KWS_CreateUser", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_KWS_UpdateParentEmail(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_KWS_UpdateParentEmail", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_UI_ShowFriends(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_UI_ShowFriends", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static void TRT_GUEST_ABI eos_named_EOS_UI_HideFriends(void* h, const void* opts, void* client_data, void* cb) {
  eos_offline_named("EOS_UI_HideFriends", "EOS_NoConnection");
  eos_async_fail(h, opts, client_data, cb);
}

static int TRT_GUEST_ABI eos_named_EOS_UI_IsFriendsVisible(void* h, const void* opts) {
  eos_offline_named("EOS_UI_IsFriendsVisible", "0");
  return eos_bool2(h, opts);
}

struct eos_local_obj {
  u32 magic;
  u32 reserved;
};
constexpr u32 k_eos_local_magic = 0x454F534Cu;  // "EOSL"

int TRT_GUEST_ABI eos_create_local3(void* h, const void* opts, void** out) {
  (void)h; (void)opts;
  if (!out) return EOS_InvalidParameters;
  auto* o = static_cast<eos_local_obj*>(calloc(1, sizeof(eos_local_obj)));
  if (!o) { *out = nullptr; return EOS_NoConnection; }
  o->magic = k_eos_local_magic;
  *out = o;
  return EOS_Success;
}

void TRT_GUEST_ABI eos_local_release1(void* p) {
  auto* o = static_cast<eos_local_obj*>(p);
  if (!o || o->magic != k_eos_local_magic) return;
  o->magic = 0;
  free(o);
}

int TRT_GUEST_ABI eos_sync_fail2(void* h, const void* opts) {
  (void)h; (void)opts;
  return EOS_NoConnection;
}

int TRT_GUEST_ABI eos_local_config2(void* h, const void* opts) {
  // Local configuration / teardown only (modification setters, relay/port
  // settings, closing a connection that never opened). Claims no network
  // state; the op that would use the configuration fails NoConnection.
  (void)h; (void)opts;
  return EOS_Success;
}

int TRT_GUEST_ABI eos_P2P_ReceivePacket(void* h, const void* opts, void* peer,
                                        void* socket_id, void* channel,
                                        void* data, u32* len) {
  (void)h; (void)opts; (void)peer; (void)socket_id; (void)channel; (void)data;
  if (len) *len = 0;
  return EOS_NotFound;  // no packet has ever arrived; polling stays honest
}

int TRT_GUEST_ABI eos_P2P_GetNextReceivedPacketSize(void* h, const void* opts,
                                                    u32* out_size) {
  (void)h; (void)opts;
  if (!out_size) return EOS_InvalidParameters;
  *out_size = 0;
  return EOS_NotFound;
}

int TRT_GUEST_ABI eos_P2P_GetRelayControl(void* h, const void* opts, int* out) {
  (void)h; (void)opts;
  if (!out) return EOS_InvalidParameters;
  *out = 0;  // EOS_RC_NoRelays
  return EOS_Success;
}

int TRT_GUEST_ABI eos_P2P_GetPortRange(void* h, const void* opts, u16* port,
                                       u16* extra) {
  (void)h; (void)opts;
  if (port) *port = 0;
  if (extra) *extra = 0;
  return EOS_Success;
}

int TRT_GUEST_ABI eos_P2P_GetNATType(void* h) {
  (void)h;
  return 0;  // EOS_NAT_Unknown
}

int TRT_GUEST_ABI eos_Lobby_GetRTCRoomName(void* h, const void* opts, char* out,
                                           u32* len) {
  (void)h; (void)opts;
  if (out && len && *len > 0) out[0] = '\0';
  if (len) *len = 0;
  return EOS_NotFound;  // no lobby, so no RTC room name
}

void* TRT_GUEST_ABI eos_RTC_GetAudioInterface(void* h) {
  static eos_iface_handle s_audio{k_eos_magic, EOS_IF_RTC};
  return h ? static_cast<void*>(&s_audio) : nullptr;
}

void* TRT_GUEST_ABI eos_RTC_GetDataInterface(void* h) {
  static eos_iface_handle s_data{k_eos_magic, EOS_IF_RTC};
  return h ? static_cast<void*>(&s_data) : nullptr;
}

// ---- GOG Galaxy offline-safe surface (Galaxy64.dll / Galaxy.dll) ----
void TRT_GUEST_ABI galaxy_Init(const void* opts) {
  (void)opts;
  g_galaxy_initialized.store(true);
  trt_core_log("galaxy: Galaxy::Init -> offline mode (not signed in)");
}
void TRT_GUEST_ABI galaxy_Shutdown(void) { g_galaxy_initialized.store(false); }
void TRT_GUEST_ABI galaxy_ProcessData(void) {}
int TRT_GUEST_ABI galaxy_IsSignedIn(void) {
  trt_core_log("galaxy: Galaxy::IsSignedIn offline (no user) -> 0 (not signed in)");
  return 0;
}
int TRT_GUEST_ABI galaxy_IsLoggedOn(void) {
  trt_core_log("galaxy: Galaxy::IsLoggedOn offline (no user) -> 0 (not logged on)");
  return 0;
}
void* TRT_GUEST_ABI galaxy_NullIface(void) { return nullptr; }

static void* TRT_GUEST_ABI galaxy_named_User(void) {
  trt_core_log("galaxy: api::User() offline (no user) -> NULL (not signed in)");
  return nullptr;
}

static void* TRT_GUEST_ABI galaxy_named_Friends(void) {
  trt_core_log("galaxy: api::Friends() offline (no user) -> NULL (not signed in)");
  return nullptr;
}

static void* TRT_GUEST_ABI galaxy_named_Stats(void) {
  trt_core_log("galaxy: api::Stats() offline (no user) -> NULL (not signed in)");
  return nullptr;
}

static void* TRT_GUEST_ABI galaxy_named_Utils(void) {
  trt_core_log("galaxy: api::Utils() offline (no user) -> NULL (not signed in)");
  return nullptr;
}

static void* TRT_GUEST_ABI galaxy_named_Apps(void) {
  trt_core_log("galaxy: api::Apps() offline (no user) -> NULL (not signed in)");
  return nullptr;
}

static void* TRT_GUEST_ABI galaxy_named_Storage(void) {
  trt_core_log("galaxy: api::Storage() offline (no user) -> NULL (not signed in)");
  return nullptr;
}


static const trt_named_fn k_eos_fns[] = {
  {"EOS_Initialize", (void*)&eos_Initialize},
  {"EOS_Shutdown", (void*)&eos_Shutdown},
  {"EOS_GetVersion", (void*)&eos_GetVersion},
  {"EOS_EResult_ToString", (void*)&eos_EResult_ToString},
  {"EOS_EResult_IsOperationComplete", (void*)&eos_EResult_IsOperationComplete},
  {"EOS_Logging_SetCallback", (void*)&eos_Logging_SetCallback},
  {"EOS_Logging_SetLogLevel", (void*)&eos_Logging_SetLogLevel},
  {"EOS_Platform_Create", (void*)&eos_Platform_Create},
  {"EOS_Platform_Release", (void*)&eos_Platform_Release},
  {"EOS_Platform_Tick", (void*)&eos_Platform_Tick},
  {"EOS_Platform_CheckForLauncherAndRestart", (void*)&eos_Platform_CheckForLauncherAndRestart},
  {"EOS_Platform_SetNetworkStatus", (void*)&eos_Platform_SetNetworkStatus},
  {"EOS_Platform_GetNetworkStatus", (void*)&eos_Platform_GetNetworkStatus},
  {"EOS_Platform_SetApplicationStatus", (void*)&eos_Platform_SetApplicationStatus},
  {"EOS_Platform_GetApplicationStatus", (void*)&eos_Platform_GetApplicationStatus},
  {"EOS_Platform_GetActiveCountryCode", (void*)&eos_Platform_GetActiveCountryCode},
  {"EOS_Platform_GetActiveLocaleCode", (void*)&eos_Platform_GetActiveLocaleCode},
  {"EOS_Platform_GetAuthInterface", (void*)&eos_Platform_GetAuthInterface},
  {"EOS_Platform_GetConnectInterface", (void*)&eos_Platform_GetConnectInterface},
  {"EOS_Platform_GetAchievementsInterface", (void*)&eos_Platform_GetAchievementsInterface},
  {"EOS_Platform_GetStatsInterface", (void*)&eos_Platform_GetStatsInterface},
  {"EOS_Platform_GetFriendsInterface", (void*)&eos_Platform_GetFriendsInterface},
  {"EOS_Platform_GetUserInfoInterface", (void*)&eos_Platform_GetUserInfoInterface},
  {"EOS_Platform_GetPresenceInterface", (void*)&eos_Platform_GetPresenceInterface},
  {"EOS_Platform_GetPlayerDataStorageInterface", (void*)&eos_Platform_GetPlayerDataStorageInterface},
  {"EOS_Platform_GetTitleStorageInterface", (void*)&eos_Platform_GetTitleStorageInterface},
  {"EOS_Platform_GetUIInterface", (void*)&eos_Platform_GetUIInterface},
  {"EOS_Platform_GetEcomInterface", (void*)&eos_Platform_GetEcomInterface},
  {"EOS_Platform_GetLobbyInterface", (void*)&eos_Platform_GetLobbyInterface},
  {"EOS_Platform_GetSessionsInterface", (void*)&eos_Platform_GetSessionsInterface},
  {"EOS_Platform_GetMetricsInterface", (void*)&eos_Platform_GetMetricsInterface},
  {"EOS_Platform_GetP2PInterface", (void*)&eos_Platform_GetP2PInterface},
  {"EOS_Platform_GetLeaderboardsInterface", (void*)&eos_Platform_GetLeaderboardsInterface},
  {"EOS_Platform_GetProgressionSnapshotInterface", (void*)&eos_Platform_GetProgressionSnapshotInterface},
  {"EOS_Platform_GetReportsInterface", (void*)&eos_Platform_GetReportsInterface},
  {"EOS_Platform_GetSanctionsInterface", (void*)&eos_Platform_GetSanctionsInterface},
  {"EOS_Platform_GetRTCInterface", (void*)&eos_Platform_GetRTCInterface},
  {"EOS_Platform_GetModsInterface", (void*)&eos_Platform_GetModsInterface},
  {"EOS_Platform_GetKWSInterface", (void*)&eos_Platform_GetKWSInterface},
  {"EOS_Platform_GetCustomInvitesInterface", (void*)&eos_Platform_GetCustomInvitesInterface},
  {"EOS_Platform_GetIntegratedPlatformInterface", (void*)&eos_Platform_GetIntegratedPlatformInterface},
  {"EOS_Platform_GetAntiCheatClientInterface", (void*)&eos_Platform_GetAntiCheatClientInterface},
  {"EOS_Auth_Login", (void*)&eos_Auth_Login},
  {"EOS_Auth_GetLoggedInAccountsCount", (void*)&eos_Auth_GetLoggedInAccountsCount},
  {"EOS_Auth_GetLoggedInAccountByIndex", (void*)&eos_Auth_GetLoggedInAccountByIndex},
  {"EOS_Auth_GetLoginStatus", (void*)&eos_Auth_GetLoginStatus},
  {"EOS_Auth_AddNotifyLoginStatusChanged", (void*)&eos_Auth_AddNotifyLoginStatusChanged},
  {"EOS_Auth_RemoveNotifyLoginStatusChanged", (void*)&eos_Auth_RemoveNotifyLoginStatusChanged},
  {"EOS_Connect_Login", (void*)&eos_Connect_Login},
  {"EOS_Connect_GetLoggedInUsersCount", (void*)&eos_Connect_GetLoggedInUsersCount},
  {"EOS_Connect_GetLoggedInUserByIndex", (void*)&eos_Connect_GetLoggedInUserByIndex},
  {"EOS_Connect_GetLoginStatus", (void*)&eos_Connect_GetLoginStatus},
  {"EOS_Connect_AddNotifyAuthExpiration", (void*)&eos_Connect_AddNotifyAuthExpiration},
  {"EOS_Connect_RemoveNotifyAuthExpiration", (void*)&eos_Connect_RemoveNotifyAuthExpiration},
  {"EOS_Connect_AddNotifyLoginStatusChanged", (void*)&eos_Connect_AddNotifyLoginStatusChanged},
  {"EOS_Connect_RemoveNotifyLoginStatusChanged", (void*)&eos_Connect_RemoveNotifyLoginStatusChanged},
  {"EOS_Ecom_QueryOwnership", (void*)&eos_Ecom_QueryOwnership},
  {"EOS_Achievements_QueryDefinitions", (void*)&eos_Achievements_QueryDefinitions},
  {"EOS_Achievements_GetAchievementDefinitionCount", (void*)&eos_Achievements_GetAchievementDefinitionCount},
  {"EOS_UI_AddNotifyDisplaySettingsUpdated", (void*)&eos_UI_AddNotifyDisplaySettingsUpdated},
  {"EOS_UI_RemoveNotifyDisplaySettingsUpdated", (void*)&eos_UI_RemoveNotifyDisplaySettingsUpdated},
  {"EOS_UI_SetToggleFriendsKey", (void*)&eos_UI_SetToggleFriendsKey},
  {"EOS_UI_SetDisplayPreference", (void*)&eos_UI_SetDisplayPreference},
  {"EOS_UI_GetFriendsVisible", (void*)&eos_UI_GetFriendsVisible},
  {"EOS_Metrics_BeginPlayerSession", (void*)&eos_Metrics_BeginPlayerSession},
  {"EOS_Metrics_EndPlayerSession", (void*)&eos_Metrics_EndPlayerSession},
  {"EOS_EpicAccountId_IsValid", (void*)&eos_EpicAccountId_IsValid},
  {"EOS_ProductUserId_IsValid", (void*)&eos_ProductUserId_IsValid},
  {"EOS_EpicAccountId_ToString", (void*)&eos_Id_ToString},
  {"EOS_ProductUserId_ToString", (void*)&eos_Id_ToString},
  {"EOS_EpicAccountId_FromString", (void*)&eos_Id_FromString},
  {"EOS_ProductUserId_FromString", (void*)&eos_Id_FromString},
  {"EOS_ByteArray_ToString", (void*)&eos_ByteArray_ToString},
  // Auth (remainder) (honest offline)
  {"EOS_Auth_Logout", (void*)&eos_named_EOS_Auth_Logout},
  {"EOS_Auth_CopyUserAuthToken", (void*)&eos_named_EOS_Auth_CopyUserAuthToken},
  {"EOS_Auth_Token_Release", (void*)&eos_release_noop1},
  {"EOS_Auth_VerifyUserAuth", (void*)&eos_named_EOS_Auth_VerifyUserAuth},
  {"EOS_Auth_QueryIdToken", (void*)&eos_named_EOS_Auth_QueryIdToken},
  {"EOS_Auth_CopyIdToken", (void*)&eos_named_EOS_Auth_CopyIdToken},
  {"EOS_Auth_IdToken_Release", (void*)&eos_release_noop1},
  {"EOS_Auth_DeletePersistentAuth", (void*)&eos_named_EOS_Auth_DeletePersistentAuth},
  {"EOS_Auth_LinkAccount", (void*)&eos_named_EOS_Auth_LinkAccount},
  // Connect (remainder) (honest offline)
  {"EOS_Connect_CreateUser", (void*)&eos_named_EOS_Connect_CreateUser},
  {"EOS_Connect_LinkAccount", (void*)&eos_named_EOS_Connect_LinkAccount},
  {"EOS_Connect_UnlinkAccount", (void*)&eos_named_EOS_Connect_UnlinkAccount},
  {"EOS_Connect_CreateDeviceId", (void*)&eos_named_EOS_Connect_CreateDeviceId},
  {"EOS_Connect_DeleteDeviceId", (void*)&eos_named_EOS_Connect_DeleteDeviceId},
  {"EOS_Connect_QueryExternalAccountMappings", (void*)&eos_named_EOS_Connect_QueryExternalAccountMappings},
  {"EOS_Connect_GetExternalAccountMappings", (void*)&eos_named_EOS_Connect_GetExternalAccountMappings},
  {"EOS_Connect_QueryProductUserIdMappings", (void*)&eos_named_EOS_Connect_QueryProductUserIdMappings},
  {"EOS_Connect_GetProductUserExternalAccountCount", (void*)&eos_named_EOS_Connect_GetProductUserExternalAccountCount},
  {"EOS_Connect_CopyProductUserExternalAccountByIndex", (void*)&eos_named_EOS_Connect_CopyProductUserExternalAccountByIndex},
  {"EOS_Connect_ExternalAccountInfo_Release", (void*)&eos_release_noop1},
  {"EOS_Connect_CopyProductUserInfo", (void*)&eos_named_EOS_Connect_CopyProductUserInfo},
  {"EOS_Connect_ProductUserInfo_Release", (void*)&eos_release_noop1},
  // Ecom (remainder) (honest offline)
  {"EOS_Ecom_QueryEntitlements", (void*)&eos_named_EOS_Ecom_QueryEntitlements},
  {"EOS_Ecom_GetEntitlementsCount", (void*)&eos_named_EOS_Ecom_GetEntitlementsCount},
  {"EOS_Ecom_CopyEntitlementByIndex", (void*)&eos_named_EOS_Ecom_CopyEntitlementByIndex},
  {"EOS_Ecom_CopyEntitlementById", (void*)&eos_named_EOS_Ecom_CopyEntitlementById},
  {"EOS_Ecom_Entitlement_Release", (void*)&eos_release_noop1},
  {"EOS_Ecom_QueryEntitlementToken", (void*)&eos_named_EOS_Ecom_QueryEntitlementToken},
  {"EOS_Ecom_RedeemEntitlements", (void*)&eos_named_EOS_Ecom_RedeemEntitlements},
  {"EOS_Ecom_QueryOffers", (void*)&eos_named_EOS_Ecom_QueryOffers},
  {"EOS_Ecom_GetOfferCount", (void*)&eos_named_EOS_Ecom_GetOfferCount},
  {"EOS_Ecom_CopyOfferByIndex", (void*)&eos_named_EOS_Ecom_CopyOfferByIndex},
  {"EOS_Ecom_CopyOfferById", (void*)&eos_named_EOS_Ecom_CopyOfferById},
  {"EOS_Ecom_CatalogOffer_Release", (void*)&eos_release_noop1},
  {"EOS_Ecom_GetOfferItemCount", (void*)&eos_named_EOS_Ecom_GetOfferItemCount},
  {"EOS_Ecom_CopyOfferItemByIndex", (void*)&eos_named_EOS_Ecom_CopyOfferItemByIndex},
  {"EOS_Ecom_CatalogItem_Release", (void*)&eos_release_noop1},
  {"EOS_Ecom_Checkout", (void*)&eos_named_EOS_Ecom_Checkout},
  {"EOS_Ecom_CopyTransactionById", (void*)&eos_named_EOS_Ecom_CopyTransactionById},
  {"EOS_Ecom_Transaction_Release", (void*)&eos_release_noop1},
  {"EOS_Ecom_Transaction_GetEntitlementsCount", (void*)&eos_named_EOS_Ecom_Transaction_GetEntitlementsCount},
  {"EOS_Ecom_Transaction_CopyEntitlementByIndex", (void*)&eos_named_EOS_Ecom_Transaction_CopyEntitlementByIndex},
  {"EOS_Ecom_QueryOwnershipToken", (void*)&eos_named_EOS_Ecom_QueryOwnershipToken},
  // Achievements (remainder) (honest offline)
  {"EOS_Achievements_QueryPlayerAchievements", (void*)&eos_named_EOS_Achievements_QueryPlayerAchievements},
  {"EOS_Achievements_UnlockAchievements", (void*)&eos_named_EOS_Achievements_UnlockAchievements},
  {"EOS_Achievements_CopyAchievementDefinitionV2ByIndex", (void*)&eos_named_EOS_Achievements_CopyAchievementDefinitionV2ByIndex},
  {"EOS_Achievements_CopyAchievementDefinitionV2ByAchievementId", (void*)&eos_named_EOS_Achievements_CopyAchievementDefinitionV2ByAchievementId},
  {"EOS_Achievements_DefinitionV2_Release", (void*)&eos_release_noop1},
  {"EOS_Achievements_GetPlayerAchievementCount", (void*)&eos_named_EOS_Achievements_GetPlayerAchievementCount},
  {"EOS_Achievements_CopyPlayerAchievementByIndex", (void*)&eos_named_EOS_Achievements_CopyPlayerAchievementByIndex},
  {"EOS_Achievements_PlayerAchievement_Release", (void*)&eos_release_noop1},
  {"EOS_Achievements_AddNotifyAchievementsUnlockedV2", (void*)&eos_notify_add},
  {"EOS_Achievements_RemoveNotifyAchievementsUnlockedV2", (void*)&eos_notify_remove},
  // Stats (honest offline)
  {"EOS_Stats_IngestStat", (void*)&eos_named_EOS_Stats_IngestStat},
  {"EOS_Stats_QueryStats", (void*)&eos_named_EOS_Stats_QueryStats},
  {"EOS_Stats_GetStatsCount", (void*)&eos_named_EOS_Stats_GetStatsCount},
  {"EOS_Stats_CopyStatByIndex", (void*)&eos_named_EOS_Stats_CopyStatByIndex},
  {"EOS_Stats_CopyStatByName", (void*)&eos_named_EOS_Stats_CopyStatByName},
  {"EOS_Stats_Stat_Release", (void*)&eos_release_noop1},
  // Leaderboards (honest offline)
  {"EOS_Leaderboards_QueryLeaderboardDefinitions", (void*)&eos_named_EOS_Leaderboards_QueryLeaderboardDefinitions},
  {"EOS_Leaderboards_GetLeaderboardDefinitionCount", (void*)&eos_named_EOS_Leaderboards_GetLeaderboardDefinitionCount},
  {"EOS_Leaderboards_CopyLeaderboardDefinitionByIndex", (void*)&eos_named_EOS_Leaderboards_CopyLeaderboardDefinitionByIndex},
  {"EOS_Leaderboards_Definition_Release", (void*)&eos_release_noop1},
  {"EOS_Leaderboards_QueryLeaderboardRanks", (void*)&eos_named_EOS_Leaderboards_QueryLeaderboardRanks},
  {"EOS_Leaderboards_GetLeaderboardRecordCount", (void*)&eos_named_EOS_Leaderboards_GetLeaderboardRecordCount},
  {"EOS_Leaderboards_CopyLeaderboardRecordByIndex", (void*)&eos_named_EOS_Leaderboards_CopyLeaderboardRecordByIndex},
  {"EOS_Leaderboards_CopyLeaderboardRecordByUserId", (void*)&eos_named_EOS_Leaderboards_CopyLeaderboardRecordByUserId},
  {"EOS_Leaderboards_LeaderboardRecord_Release", (void*)&eos_release_noop1},
  {"EOS_Leaderboards_QueryLeaderboardUserScores", (void*)&eos_named_EOS_Leaderboards_QueryLeaderboardUserScores},
  {"EOS_Leaderboards_GetLeaderboardUserScoreCount", (void*)&eos_named_EOS_Leaderboards_GetLeaderboardUserScoreCount},
  {"EOS_Leaderboards_CopyLeaderboardUserScoreByIndex", (void*)&eos_named_EOS_Leaderboards_CopyLeaderboardUserScoreByIndex},
  {"EOS_Leaderboards_LeaderboardUserScore_Release", (void*)&eos_release_noop1},
  // Friends (honest offline)
  {"EOS_Friends_QueryFriends", (void*)&eos_named_EOS_Friends_QueryFriends},
  {"EOS_Friends_GetFriendsCount", (void*)&eos_named_EOS_Friends_GetFriendsCount},
  {"EOS_Friends_GetFriendAtIndex", (void*)&eos_named_EOS_Friends_GetFriendAtIndex},
  {"EOS_Friends_GetStatus", (void*)&eos_named_EOS_Friends_GetStatus},
  {"EOS_Friends_SendInvite", (void*)&eos_named_EOS_Friends_SendInvite},
  {"EOS_Friends_AcceptInvite", (void*)&eos_named_EOS_Friends_AcceptInvite},
  {"EOS_Friends_RejectInvite", (void*)&eos_named_EOS_Friends_RejectInvite},
  {"EOS_Friends_AddNotifyFriendsUpdate", (void*)&eos_notify_add},
  {"EOS_Friends_RemoveNotifyFriendsUpdate", (void*)&eos_notify_remove},
  // UserInfo (honest offline)
  {"EOS_UserInfo_QueryUserInfo", (void*)&eos_named_EOS_UserInfo_QueryUserInfo},
  {"EOS_UserInfo_CopyUserInfo", (void*)&eos_named_EOS_UserInfo_CopyUserInfo},
  {"EOS_UserInfo_Release", (void*)&eos_release_noop1},
  {"EOS_UserInfo_QueryUserInfoByDisplayName", (void*)&eos_named_EOS_UserInfo_QueryUserInfoByDisplayName},
  {"EOS_UserInfo_GetUserInfoCount", (void*)&eos_named_EOS_UserInfo_GetUserInfoCount},
  {"EOS_UserInfo_CopyUserInfoByIndex", (void*)&eos_named_EOS_UserInfo_CopyUserInfoByIndex},
  {"EOS_UserInfo_CopyBestDisplayName", (void*)&eos_named_EOS_UserInfo_CopyBestDisplayName},
  {"EOS_UserInfo_BestDisplayName_Release", (void*)&eos_release_noop1},
  // Presence (honest offline)
  {"EOS_Presence_QueryPresence", (void*)&eos_named_EOS_Presence_QueryPresence},
  {"EOS_Presence_HasPresence", (void*)&eos_named_EOS_Presence_HasPresence},
  {"EOS_Presence_CopyPresence", (void*)&eos_named_EOS_Presence_CopyPresence},
  {"EOS_Presence_Info_Release", (void*)&eos_release_noop1},
  {"EOS_Presence_CreatePresenceModification", (void*)&eos_create_local3},
  {"EOS_PresenceModification_SetStatus", (void*)&eos_local_config2},
  {"EOS_PresenceModification_SetRawRichText", (void*)&eos_local_config2},
  {"EOS_PresenceModification_SetData", (void*)&eos_local_config2},
  {"EOS_PresenceModification_DeleteData", (void*)&eos_local_config2},
  {"EOS_PresenceModification_SetJoinInfo", (void*)&eos_local_config2},
  {"EOS_PresenceModification_Release", (void*)&eos_local_release1},
  {"EOS_Presence_SetPresence", (void*)&eos_named_EOS_Presence_SetPresence},
  {"EOS_Presence_AddNotifyOnPresenceChanged", (void*)&eos_notify_add},
  {"EOS_Presence_RemoveNotifyOnPresenceChanged", (void*)&eos_notify_remove},
  // PlayerDataStorage (honest offline)
  {"EOS_PlayerDataStorage_QueryFileList", (void*)&eos_named_EOS_PlayerDataStorage_QueryFileList},
  {"EOS_PlayerDataStorage_GetFileMetadataCount", (void*)&eos_named_EOS_PlayerDataStorage_GetFileMetadataCount},
  {"EOS_PlayerDataStorage_CopyFileMetadataAtIndex", (void*)&eos_named_EOS_PlayerDataStorage_CopyFileMetadataAtIndex},
  {"EOS_PlayerDataStorage_CopyFileMetadataByFilename", (void*)&eos_named_EOS_PlayerDataStorage_CopyFileMetadataByFilename},
  {"EOS_PlayerDataStorage_FileMetadata_Release", (void*)&eos_release_noop1},
  {"EOS_PlayerDataStorage_ReadFile", (void*)&eos_named_EOS_PlayerDataStorage_ReadFile},
  {"EOS_PlayerDataStorage_WriteFile", (void*)&eos_named_EOS_PlayerDataStorage_WriteFile},
  {"EOS_PlayerDataStorage_DuplicateFile", (void*)&eos_named_EOS_PlayerDataStorage_DuplicateFile},
  {"EOS_PlayerDataStorage_DeleteFile", (void*)&eos_named_EOS_PlayerDataStorage_DeleteFile},
  // TitleStorage (honest offline)
  {"EOS_TitleStorage_QueryFileList", (void*)&eos_named_EOS_TitleStorage_QueryFileList},
  {"EOS_TitleStorage_GetFileMetadataCount", (void*)&eos_named_EOS_TitleStorage_GetFileMetadataCount},
  {"EOS_TitleStorage_CopyFileMetadataAtIndex", (void*)&eos_named_EOS_TitleStorage_CopyFileMetadataAtIndex},
  {"EOS_TitleStorage_CopyFileMetadataByFilename", (void*)&eos_named_EOS_TitleStorage_CopyFileMetadataByFilename},
  {"EOS_TitleStorage_FileMetadata_Release", (void*)&eos_release_noop1},
  {"EOS_TitleStorage_ReadFile", (void*)&eos_named_EOS_TitleStorage_ReadFile},
  {"EOS_TitleStorage_DeleteCache", (void*)&eos_named_EOS_TitleStorage_DeleteCache},
  // Lobby (honest offline)
  {"EOS_Lobby_CreateLobby", (void*)&eos_named_EOS_Lobby_CreateLobby},
  {"EOS_Lobby_DestroyLobby", (void*)&eos_named_EOS_Lobby_DestroyLobby},
  {"EOS_Lobby_JoinLobby", (void*)&eos_named_EOS_Lobby_JoinLobby},
  {"EOS_Lobby_LeaveLobby", (void*)&eos_named_EOS_Lobby_LeaveLobby},
  {"EOS_Lobby_UpdateLobby", (void*)&eos_named_EOS_Lobby_UpdateLobby},
  {"EOS_Lobby_PromoteMember", (void*)&eos_named_EOS_Lobby_PromoteMember},
  {"EOS_Lobby_KickMember", (void*)&eos_named_EOS_Lobby_KickMember},
  {"EOS_Lobby_HardMuteMember", (void*)&eos_named_EOS_Lobby_HardMuteMember},
  {"EOS_Lobby_CreateLobbyModification", (void*)&eos_create_local3},
  {"EOS_Lobby_CreateLobbySearch", (void*)&eos_create_local3},
  {"EOS_Lobby_CopyLobbyDetailsHandle", (void*)&eos_named_EOS_Lobby_CopyLobbyDetailsHandle},
  {"EOS_Lobby_IsRTCRoomConnected", (void*)&eos_named_EOS_Lobby_IsRTCRoomConnected},
  {"EOS_LobbyModification_SetBucketId", (void*)&eos_local_config2},
  {"EOS_LobbyModification_SetMaxMembers", (void*)&eos_local_config2},
  {"EOS_LobbyModification_SetPermissionLevel", (void*)&eos_local_config2},
  {"EOS_LobbyModification_SetAllowInvites", (void*)&eos_local_config2},
  {"EOS_LobbyModification_SetEnableRTCRoom", (void*)&eos_local_config2},
  {"EOS_LobbyModification_AddAttribute", (void*)&eos_local_config2},
  {"EOS_LobbyModification_RemoveAttribute", (void*)&eos_local_config2},
  {"EOS_LobbyModification_AddMemberAttribute", (void*)&eos_local_config2},
  {"EOS_LobbyModification_RemoveMemberAttribute", (void*)&eos_local_config2},
  {"EOS_LobbyModification_Release", (void*)&eos_local_release1},
  {"EOS_LobbySearch_SetLobbyId", (void*)&eos_local_config2},
  {"EOS_LobbySearch_SetMaxResults", (void*)&eos_local_config2},
  {"EOS_LobbySearch_SetParameter", (void*)&eos_local_config2},
  {"EOS_LobbySearch_SetTargetUserId", (void*)&eos_local_config2},
  {"EOS_LobbySearch_Find", (void*)&eos_named_EOS_LobbySearch_Find},
  {"EOS_LobbySearch_GetSearchResultCount", (void*)&eos_named_EOS_LobbySearch_GetSearchResultCount},
  {"EOS_LobbySearch_CopySearchResultByIndex", (void*)&eos_named_EOS_LobbySearch_CopySearchResultByIndex},
  {"EOS_LobbySearch_Release", (void*)&eos_local_release1},
  {"EOS_LobbyDetails_CopyInfo", (void*)&eos_named_EOS_LobbyDetails_CopyInfo},
  {"EOS_LobbyDetails_Info_Release", (void*)&eos_release_noop1},
  {"EOS_LobbyDetails_GetMemberCount", (void*)&eos_named_EOS_LobbyDetails_GetMemberCount},
  {"EOS_LobbyDetails_GetMemberByIndex", (void*)&eos_named_EOS_LobbyDetails_GetMemberByIndex},
  {"EOS_LobbyDetails_CopyMemberInfo", (void*)&eos_named_EOS_LobbyDetails_CopyMemberInfo},
  {"EOS_LobbyDetails_MemberInfo_Release", (void*)&eos_release_noop1},
  {"EOS_LobbyDetails_GetLobbyOwner", (void*)&eos_named_EOS_LobbyDetails_GetLobbyOwner},
  {"EOS_LobbyDetails_GetAttributeCount", (void*)&eos_named_EOS_LobbyDetails_GetAttributeCount},
  {"EOS_LobbyDetails_CopyAttributeByIndex", (void*)&eos_named_EOS_LobbyDetails_CopyAttributeByIndex},
  {"EOS_LobbyDetails_CopyAttributeByKey", (void*)&eos_named_EOS_LobbyDetails_CopyAttributeByKey},
  {"EOS_LobbyDetails_Attribute_Release", (void*)&eos_release_noop1},
  {"EOS_LobbyDetails_GetMemberAttributeCount", (void*)&eos_named_EOS_LobbyDetails_GetMemberAttributeCount},
  {"EOS_LobbyDetails_CopyMemberAttributeByIndex", (void*)&eos_named_EOS_LobbyDetails_CopyMemberAttributeByIndex},
  {"EOS_LobbyDetails_CopyMemberAttributeByKey", (void*)&eos_named_EOS_LobbyDetails_CopyMemberAttributeByKey},
  {"EOS_LobbyDetails_Release", (void*)&eos_release_noop1},
  {"EOS_Lobby_AddNotifyLobbyUpdate", (void*)&eos_notify_add},
  {"EOS_Lobby_RemoveNotifyLobbyUpdate", (void*)&eos_notify_remove},
  {"EOS_Lobby_AddNotifyLobbyMemberUpdate", (void*)&eos_notify_add},
  {"EOS_Lobby_RemoveNotifyLobbyMemberUpdate", (void*)&eos_notify_remove},
  {"EOS_Lobby_AddNotifyLobbyMemberStatusReceived", (void*)&eos_notify_add},
  {"EOS_Lobby_RemoveNotifyLobbyMemberStatusReceived", (void*)&eos_notify_remove},
  {"EOS_Lobby_AddNotifyLobbyInviteReceived", (void*)&eos_notify_add},
  {"EOS_Lobby_RemoveNotifyLobbyInviteReceived", (void*)&eos_notify_remove},
  {"EOS_Lobby_AddNotifyLobbyInviteAccepted", (void*)&eos_notify_add},
  {"EOS_Lobby_RemoveNotifyLobbyInviteAccepted", (void*)&eos_notify_remove},
  {"EOS_Lobby_AddNotifyJoinLobbyAccepted", (void*)&eos_notify_add},
  {"EOS_Lobby_RemoveNotifyJoinLobbyAccepted", (void*)&eos_notify_remove},
  {"EOS_Lobby_AddNotifyLeaveLobbyRequested", (void*)&eos_notify_add},
  {"EOS_Lobby_RemoveNotifyLeaveLobbyRequested", (void*)&eos_notify_remove},
  // Sessions (honest offline)
  {"EOS_Sessions_CreateSessionModification", (void*)&eos_create_local3},
  {"EOS_Sessions_UpdateSession", (void*)&eos_named_EOS_Sessions_UpdateSession},
  {"EOS_Sessions_DestroySession", (void*)&eos_named_EOS_Sessions_DestroySession},
  {"EOS_Sessions_JoinSession", (void*)&eos_named_EOS_Sessions_JoinSession},
  {"EOS_Sessions_StartSession", (void*)&eos_named_EOS_Sessions_StartSession},
  {"EOS_Sessions_EndSession", (void*)&eos_named_EOS_Sessions_EndSession},
  {"EOS_Sessions_RegisterPlayers", (void*)&eos_named_EOS_Sessions_RegisterPlayers},
  {"EOS_Sessions_UnregisterPlayers", (void*)&eos_named_EOS_Sessions_UnregisterPlayers},
  {"EOS_Sessions_CreateSessionSearch", (void*)&eos_create_local3},
  {"EOS_Sessions_CopyActiveSessionHandle", (void*)&eos_named_EOS_Sessions_CopyActiveSessionHandle},
  {"EOS_Sessions_DumpSessionState", (void*)&eos_named_EOS_Sessions_DumpSessionState},
  {"EOS_SessionModification_SetSessionId", (void*)&eos_local_config2},
  {"EOS_SessionModification_SetHostAddress", (void*)&eos_local_config2},
  {"EOS_SessionModification_SetPermissionLevel", (void*)&eos_local_config2},
  {"EOS_SessionModification_SetJoinInProgressAllowed", (void*)&eos_local_config2},
  {"EOS_SessionModification_SetMaxPlayers", (void*)&eos_local_config2},
  {"EOS_SessionModification_SetSanctionsEnabled", (void*)&eos_local_config2},
  {"EOS_SessionModification_AddAttribute", (void*)&eos_local_config2},
  {"EOS_SessionModification_RemoveAttribute", (void*)&eos_local_config2},
  {"EOS_SessionModification_Release", (void*)&eos_local_release1},
  {"EOS_SessionSearch_SetSessionId", (void*)&eos_local_config2},
  {"EOS_SessionSearch_SetMaxResults", (void*)&eos_local_config2},
  {"EOS_SessionSearch_SetParameter", (void*)&eos_local_config2},
  {"EOS_SessionSearch_SetTargetUserId", (void*)&eos_local_config2},
  {"EOS_SessionSearch_Find", (void*)&eos_named_EOS_SessionSearch_Find},
  {"EOS_SessionSearch_GetSearchResultCount", (void*)&eos_named_EOS_SessionSearch_GetSearchResultCount},
  {"EOS_SessionSearch_CopySearchResultByIndex", (void*)&eos_named_EOS_SessionSearch_CopySearchResultByIndex},
  {"EOS_SessionSearch_Release", (void*)&eos_local_release1},
  {"EOS_SessionDetails_CopyInfo", (void*)&eos_named_EOS_SessionDetails_CopyInfo},
  {"EOS_SessionDetails_Info_Release", (void*)&eos_release_noop1},
  {"EOS_SessionDetails_GetSessionAttributeCount", (void*)&eos_named_EOS_SessionDetails_GetSessionAttributeCount},
  {"EOS_SessionDetails_CopySessionAttributeByIndex", (void*)&eos_named_EOS_SessionDetails_CopySessionAttributeByIndex},
  {"EOS_SessionDetails_CopySessionAttributeByKey", (void*)&eos_named_EOS_SessionDetails_CopySessionAttributeByKey},
  {"EOS_SessionDetails_Attribute_Release", (void*)&eos_release_noop1},
  {"EOS_SessionDetails_Release", (void*)&eos_release_noop1},
  {"EOS_ActiveSession_CopyInfo", (void*)&eos_named_EOS_ActiveSession_CopyInfo},
  {"EOS_ActiveSession_Info_Release", (void*)&eos_release_noop1},
  {"EOS_ActiveSession_GetRegisteredPlayerCount", (void*)&eos_named_EOS_ActiveSession_GetRegisteredPlayerCount},
  {"EOS_ActiveSession_GetRegisteredPlayerByIndex", (void*)&eos_named_EOS_ActiveSession_GetRegisteredPlayerByIndex},
  {"EOS_ActiveSession_Release", (void*)&eos_release_noop1},
  {"EOS_Sessions_AddNotifySessionInviteReceived", (void*)&eos_notify_add},
  {"EOS_Sessions_RemoveNotifySessionInviteReceived", (void*)&eos_notify_remove},
  {"EOS_Sessions_AddNotifySessionInviteAccepted", (void*)&eos_notify_add},
  {"EOS_Sessions_RemoveNotifySessionInviteAccepted", (void*)&eos_notify_remove},
  {"EOS_Sessions_AddNotifyJoinSessionAccepted", (void*)&eos_notify_add},
  {"EOS_Sessions_RemoveNotifyJoinSessionAccepted", (void*)&eos_notify_remove},
  // P2P (honest offline)
  {"EOS_P2P_SendPacket", (void*)&eos_named_EOS_P2P_SendPacket},
  {"EOS_P2P_AcceptConnection", (void*)&eos_named_EOS_P2P_AcceptConnection},
  {"EOS_P2P_CloseConnection", (void*)&eos_local_config2},
  {"EOS_P2P_CloseConnections", (void*)&eos_local_config2},
  {"EOS_P2P_ClearPacketQueue", (void*)&eos_local_config2},
  {"EOS_P2P_SetRelayControl", (void*)&eos_local_config2},
  {"EOS_P2P_SetPortRange", (void*)&eos_local_config2},
  {"EOS_P2P_QueryNATType", (void*)&eos_named_EOS_P2P_QueryNATType},
  {"EOS_P2P_AddNotifyIncomingPacketQueueFull", (void*)&eos_notify_add},
  {"EOS_P2P_RemoveNotifyIncomingPacketQueueFull", (void*)&eos_notify_remove},
  {"EOS_P2P_AddNotifyPeerConnectionRequest", (void*)&eos_notify_add},
  {"EOS_P2P_RemoveNotifyPeerConnectionRequest", (void*)&eos_notify_remove},
  {"EOS_P2P_AddNotifyPeerConnectionEstablished", (void*)&eos_notify_add},
  {"EOS_P2P_RemoveNotifyPeerConnectionEstablished", (void*)&eos_notify_remove},
  {"EOS_P2P_AddNotifyPeerConnectionInterrupted", (void*)&eos_notify_add},
  {"EOS_P2P_RemoveNotifyPeerConnectionInterrupted", (void*)&eos_notify_remove},
  {"EOS_P2P_AddNotifyPeerConnectionClosed", (void*)&eos_notify_add},
  {"EOS_P2P_RemoveNotifyPeerConnectionClosed", (void*)&eos_notify_remove},
  // RTC (honest offline)
  {"EOS_RTC_JoinRoom", (void*)&eos_named_EOS_RTC_JoinRoom},
  {"EOS_RTC_LeaveRoom", (void*)&eos_named_EOS_RTC_LeaveRoom},
  {"EOS_RTC_BlockParticipant", (void*)&eos_named_EOS_RTC_BlockParticipant},
  {"EOS_RTC_SetSetting", (void*)&eos_local_config2},
  {"EOS_RTC_AddNotifyDisconnected", (void*)&eos_notify_add},
  {"EOS_RTC_RemoveNotifyDisconnected", (void*)&eos_notify_remove},
  {"EOS_RTC_AddNotifyParticipantStatusChanged", (void*)&eos_notify_add},
  {"EOS_RTC_RemoveNotifyParticipantStatusChanged", (void*)&eos_notify_remove},
  {"EOS_RTC_AddNotifyRoomStatisticsUpdated", (void*)&eos_notify_add},
  {"EOS_RTC_RemoveNotifyRoomStatisticsUpdated", (void*)&eos_notify_remove},
  {"EOS_RTCAudio_AddNotifyAudioBeforeRender", (void*)&eos_notify_add},
  {"EOS_RTCAudio_RemoveNotifyAudioBeforeRender", (void*)&eos_notify_remove},
  {"EOS_RTCAudio_AddNotifyAudioBeforeSend", (void*)&eos_notify_add},
  {"EOS_RTCAudio_RemoveNotifyAudioBeforeSend", (void*)&eos_notify_remove},
  {"EOS_RTCAudio_AddNotifyAudioDevicesChanged", (void*)&eos_notify_add},
  {"EOS_RTCAudio_RemoveNotifyAudioDevicesChanged", (void*)&eos_notify_remove},
  {"EOS_RTCAudio_UpdateReceiving", (void*)&eos_named_EOS_RTCAudio_UpdateReceiving},
  {"EOS_RTCAudio_UpdateSending", (void*)&eos_named_EOS_RTCAudio_UpdateSending},
  {"EOS_RTCAudio_QueryInputDevicesInfo", (void*)&eos_named_EOS_RTCAudio_QueryInputDevicesInfo},
  {"EOS_RTCAudio_GetInputDevicesCount", (void*)&eos_named_EOS_RTCAudio_GetInputDevicesCount},
  {"EOS_RTCAudio_CopyInputDeviceInformationByIndex", (void*)&eos_named_EOS_RTCAudio_CopyInputDeviceInformationByIndex},
  {"EOS_RTCAudio_InputDeviceInformation_Release", (void*)&eos_release_noop1},
  {"EOS_RTCAudio_QueryOutputDevicesInfo", (void*)&eos_named_EOS_RTCAudio_QueryOutputDevicesInfo},
  {"EOS_RTCAudio_GetOutputDevicesCount", (void*)&eos_named_EOS_RTCAudio_GetOutputDevicesCount},
  {"EOS_RTCAudio_CopyOutputDeviceInformationByIndex", (void*)&eos_named_EOS_RTCAudio_CopyOutputDeviceInformationByIndex},
  {"EOS_RTCAudio_OutputDeviceInformation_Release", (void*)&eos_release_noop1},
  {"EOS_RTCData_AddNotifyDataReceived", (void*)&eos_notify_add},
  {"EOS_RTCData_RemoveNotifyDataReceived", (void*)&eos_notify_remove},
  {"EOS_RTCData_SendData", (void*)&eos_named_EOS_RTCData_SendData},
  // Sanctions (honest offline)
  {"EOS_Sanctions_QueryActivePlayerSanctions", (void*)&eos_named_EOS_Sanctions_QueryActivePlayerSanctions},
  {"EOS_Sanctions_GetPlayerSanctionCount", (void*)&eos_named_EOS_Sanctions_GetPlayerSanctionCount},
  {"EOS_Sanctions_CopyPlayerSanctionByIndex", (void*)&eos_named_EOS_Sanctions_CopyPlayerSanctionByIndex},
  {"EOS_Sanctions_PlayerSanction_Release", (void*)&eos_release_noop1},
  {"EOS_Sanctions_CreatePlayerSanctionAppeal", (void*)&eos_named_EOS_Sanctions_CreatePlayerSanctionAppeal},
  // Reports (honest offline)
  {"EOS_Reports_SendPlayerBehaviorReport", (void*)&eos_named_EOS_Reports_SendPlayerBehaviorReport},
  // Mods (honest offline)
  {"EOS_Mods_EnumerateMods", (void*)&eos_named_EOS_Mods_EnumerateMods},
  {"EOS_Mods_CopyModInfo", (void*)&eos_named_EOS_Mods_CopyModInfo},
  {"EOS_Mods_ModInfo_Release", (void*)&eos_release_noop1},
  {"EOS_Mods_InstallMod", (void*)&eos_named_EOS_Mods_InstallMod},
  {"EOS_Mods_UninstallMod", (void*)&eos_named_EOS_Mods_UninstallMod},
  {"EOS_Mods_UpdateMod", (void*)&eos_named_EOS_Mods_UpdateMod},
  // CustomInvites (honest offline)
  {"EOS_CustomInvites_SendCustomInvite", (void*)&eos_named_EOS_CustomInvites_SendCustomInvite},
  {"EOS_CustomInvites_SetCustomInvite", (void*)&eos_local_config2},
  {"EOS_CustomInvites_FinalizeInvite", (void*)&eos_named_EOS_CustomInvites_FinalizeInvite},
  {"EOS_CustomInvites_RejectInvite", (void*)&eos_named_EOS_CustomInvites_RejectInvite},
  {"EOS_CustomInvites_AddNotifyCustomInviteReceived", (void*)&eos_notify_add},
  {"EOS_CustomInvites_RemoveNotifyCustomInviteReceived", (void*)&eos_notify_remove},
  {"EOS_CustomInvites_AddNotifyCustomInviteAccepted", (void*)&eos_notify_add},
  {"EOS_CustomInvites_RemoveNotifyCustomInviteAccepted", (void*)&eos_notify_remove},
  {"EOS_CustomInvites_AddNotifyRequestToJoinReceived", (void*)&eos_notify_add},
  {"EOS_CustomInvites_RemoveNotifyRequestToJoinReceived", (void*)&eos_notify_remove},
  // ProgressionSnapshot (honest offline)
  {"EOS_ProgressionSnapshot_BeginSnapshot", (void*)&eos_named_EOS_ProgressionSnapshot_BeginSnapshot},
  {"EOS_ProgressionSnapshot_AddProgression", (void*)&eos_named_EOS_ProgressionSnapshot_AddProgression},
  {"EOS_ProgressionSnapshot_SubmitSnapshot", (void*)&eos_named_EOS_ProgressionSnapshot_SubmitSnapshot},
  {"EOS_ProgressionSnapshot_DeleteSnapshot", (void*)&eos_named_EOS_ProgressionSnapshot_DeleteSnapshot},
  // KWS (honest offline)
  {"EOS_KWS_QueryAgeGate", (void*)&eos_named_EOS_KWS_QueryAgeGate},
  {"EOS_KWS_RequestPermissions", (void*)&eos_named_EOS_KWS_RequestPermissions},
  {"EOS_KWS_GetPermissionsCount", (void*)&eos_named_EOS_KWS_GetPermissionsCount},
  {"EOS_KWS_CopyPermissionByKey", (void*)&eos_named_EOS_KWS_CopyPermissionByKey},
  {"EOS_KWS_PermissionStatus_Release", (void*)&eos_release_noop1},
  {"EOS_KWS_CreateUser", (void*)&eos_named_EOS_KWS_CreateUser},
  {"EOS_KWS_UpdateParentEmail", (void*)&eos_named_EOS_KWS_UpdateParentEmail},
  // UI (remainder) (honest offline)
  {"EOS_UI_ShowFriends", (void*)&eos_named_EOS_UI_ShowFriends},
  {"EOS_UI_HideFriends", (void*)&eos_named_EOS_UI_HideFriends},
  {"EOS_UI_IsFriendsVisible", (void*)&eos_named_EOS_UI_IsFriendsVisible},
  // Special signatures (honest offline)
  {"EOS_P2P_ReceivePacket", (void*)&eos_P2P_ReceivePacket},
  {"EOS_P2P_GetNextReceivedPacketSize", (void*)&eos_P2P_GetNextReceivedPacketSize},
  {"EOS_P2P_GetRelayControl", (void*)&eos_P2P_GetRelayControl},
  {"EOS_P2P_GetPortRange", (void*)&eos_P2P_GetPortRange},
  {"EOS_P2P_GetNATType", (void*)&eos_P2P_GetNATType},
  {"EOS_Lobby_GetRTCRoomName", (void*)&eos_Lobby_GetRTCRoomName},
  {"EOS_RTC_GetAudioInterface", (void*)&eos_RTC_GetAudioInterface},
  {"EOS_RTC_GetDataInterface", (void*)&eos_RTC_GetDataInterface},
  {"EOS_ContinuanceToken_IsValid", (void*)&eos_EpicAccountId_IsValid},
};

static const trt_named_fn k_galaxy_fns[] = {
  {"Galaxy_Init", (void*)&galaxy_Init},
  {"Galaxy_Shutdown", (void*)&galaxy_Shutdown},
  {"Galaxy_ProcessData", (void*)&galaxy_ProcessData},
  {"Galaxy_IsSignedIn", (void*)&galaxy_IsSignedIn},
  {"Galaxy_IsLoggedOn", (void*)&galaxy_IsLoggedOn},
  {"?Init@api@galaxy@@YAXAEBUInitOptions@12@@Z", (void*)&galaxy_Init},
  {"?Shutdown@api@galaxy@@YAXXZ", (void*)&galaxy_Shutdown},
  {"?ProcessData@api@galaxy@@YAXXZ", (void*)&galaxy_ProcessData},
  {"?User@api@galaxy@@YAPEAVIUser@12@XZ", (void*)&galaxy_named_User},
  {"?Friends@api@galaxy@@YAPEAVIFriends@12@XZ", (void*)&galaxy_named_Friends},
  {"?Stats@api@galaxy@@YAPEAVIStats@12@XZ", (void*)&galaxy_named_Stats},
  {"?Utils@api@galaxy@@YAPEAVIUtils@12@XZ", (void*)&galaxy_named_Utils},
  {"?Apps@api@galaxy@@YAPEAVIApps@12@XZ", (void*)&galaxy_named_Apps},
  {"?Storage@api@galaxy@@YAPEAVIStorage@12@XZ", (void*)&galaxy_named_Storage},
};

int trt_bridge_register_eos(void) {
  static const char* const k_eos_dlls[] = {
    "EOSSDK-Win64-Shipping.dll",
    "EOSSDK-Win32-Shipping.dll",
    "EOSSDK-Win64-Shipping-L.dll",
  };
  for (size_t i = 0; i < sizeof(k_eos_dlls) / sizeof(k_eos_dlls[0]); ++i) {
    trt_module_register(k_eos_dlls[i], TRT_ROUTE_BUILTIN, k_eos_fns,
                        static_cast<u32>(sizeof(k_eos_fns) / sizeof(k_eos_fns[0])));
  }
  static const char* const k_galaxy_dlls[] = {
    "Galaxy64.dll",
    "Galaxy.dll",
  };
  for (size_t i = 0; i < sizeof(k_galaxy_dlls) / sizeof(k_galaxy_dlls[0]); ++i) {
    trt_module_register(k_galaxy_dlls[i], TRT_ROUTE_BUILTIN, k_galaxy_fns,
                        static_cast<u32>(sizeof(k_galaxy_fns) / sizeof(k_galaxy_fns[0])));
  }
  return 0;
}

}  // extern "C"
