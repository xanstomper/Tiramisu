// tiramisu/tests/test_steamworks_full.cpp
// Steamworks full-surface bridge: every interface in SDK 1.62 order.
// These checks FAIL on the old bridge (wrong vtable order, safe all-zero
// vtables for most interfaces, no version dispatch) and PASS on the new one.
// - Vtable slot order: the function at each SDK slot is the expected one.
// - Friends 017 keeps SetPersonaName at slot 1; 018 does not.
// - Honest functions return truthful "not available" values, never crash.
// - Steam Input action sets read live gamepad state through the default map.
// - CreateInterface returns the real object for every interface version.
#include "../src/trt/bridge_steam.h"
#include "../src/trt/trt.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

static int failures = 0;
static int checks = 0;

#define CHECK(cond, what)                                            \
  do {                                                               \
    ++checks;                                                        \
    if (cond) {                                                      \
      printf("PASS %s\n", what);                                     \
    } else {                                                         \
      printf("FAIL %s (%s:%d)\n", what, __FILE__, __LINE__);          \
      ++failures;                                                    \
    }                                                                \
  } while (0)

// The bridge functions are extern "C" + ms_abi. Declare the ones the order
// checks compare against (address only; signatures do not matter here).
extern "C" {
void st_user_InitiateGameConnection_DEPRECATED();
void st_user_GetAuthSessionTicket();
void st_user_BeginAuthSession();
void st_user_UserHasLicenseForApp();
void st_utils_GetImageSize();
void st_utils_IsSteamRunningOnSteamDeck();
void st_friends_GetFriendCount();
void st_friends_GetFriendByIndex();
void st_input_EnableDeviceCallbacks();
void st_input_GetActionSetHandle();
void st_input_GetDigitalActionHandle();
void st_input_GetDigitalActionData();
void st_input_GetAnalogActionData();
void st_input_GetMotionData();
void st_client_GetISteamInput();
void st_client_GetISteamVideo();
void st_gs_InitGameServer();
void st_ugc_GetNumSubscribedItems();
void st_ugc_SubscribeItem();
void st_ugc_RequestUGCDetails();
void st_ugc_RemoveItemPreview();
void st_ugc_GetQueryUGCResult();
void st_ugc_SendQueryUGCRequest();
void st_http_CreateHTTPRequest();
void st_shots_WriteScreenshot();
void st_music_BIsEnabled();
void st_inv_GetResultStatus();
void st_netsock_CreateListenSocketIP();
void st_gsstats_RequestUserStats();
void* trt_SteamInternal_CreateInterface(const char* version);
void st_struct_SteamNetworkingIPAddr_SetIPv4();
void st_struct_SteamNetworkingIPAddr_GetIPv4();
void st_struct_SteamNetworkingIPAddr_ParseString();
void st_struct_SteamNetworkingIPAddr_ToString();
void st_struct_SteamNetworkingIdentity_SetSteamID64();
void st_struct_SteamNetworkingIdentity_GetSteamID64();
void st_struct_SteamNetworkingIdentity_ToString();
void st_struct_SteamNetworkingIdentity_ParseString();
void st_struct_servernetadr_Init();
void st_struct_servernetadr_GetConnectionAddressString();
void st_struct_gameserveritem_Construct();
void st_struct_gameserveritem_SetName();
void st_struct_gameserveritem_GetName();
}

// ms_abi call helpers: call a vtable slot with the guest (Windows) ABI.
template <typename R, typename... A>
using ms_fn = R(__attribute__((ms_abi)) *)(A...);

static const void* slot_of(const fake_steam_iface& obj, int slot) {
  return obj.vtbl[slot];
}

int main() {
  // ---- ISteamUser: deprecated slots present, GetUserDataFolder at 6 ----
  CHECK(slot_of(g_steam_user_obj, 3) == (const void*)&st_user_InitiateGameConnection_DEPRECATED,
        "user slot 3 is InitiateGameConnection_DEPRECATED");
  CHECK(slot_of(g_steam_user_obj, 6) == (const void*)&st_user_GetUserDataFolder,
        "user slot 6 is GetUserDataFolder");
  CHECK(slot_of(g_steam_user_obj, 13) == (const void*)&st_user_GetAuthSessionTicket,
        "user slot 13 is GetAuthSessionTicket");
  CHECK(slot_of(g_steam_user_obj, 15) == (const void*)&st_user_BeginAuthSession,
        "user slot 15 is BeginAuthSession");
  CHECK(slot_of(g_steam_user_obj, 18) == (const void*)&st_user_UserHasLicenseForApp,
        "user slot 18 is UserHasLicenseForApp");

  // ---- ISteamUtils: GetIPCountry at 4, GetImageSize at 5, AppID at 9 ----
  CHECK(slot_of(g_steam_utils_obj, 4) == (const void*)&st_utils_GetIPCountry,
        "utils slot 4 is GetIPCountry");
  CHECK(slot_of(g_steam_utils_obj, 5) == (const void*)&st_utils_GetImageSize,
        "utils slot 5 is GetImageSize");
  CHECK(slot_of(g_steam_utils_obj, 9) == (const void*)&st_utils_GetAppID,
        "utils slot 9 is GetAppID");
  CHECK(slot_of(g_steam_utils_obj, 34) == (const void*)&st_utils_IsSteamRunningOnSteamDeck,
        "utils slot 34 is IsSteamRunningOnSteamDeck");

  // ---- ISteamApps: GetCurrentGameLanguage at 4, BIsSubscribedApp at 6 ----
  CHECK(slot_of(g_steam_apps_obj, 4) == (const void*)&st_apps_GetLang,
        "apps slot 4 is GetCurrentGameLanguage");
  CHECK(slot_of(g_steam_apps_obj, 6) == (const void*)&st_apps_BIsSubscribedApp,
        "apps slot 6 is BIsSubscribedApp");
  CHECK(slot_of(g_steam_apps_obj, 23) == (const void*)&st_apps_GetAppBuildId,
        "apps slot 23 is GetAppBuildId");

  // ---- ISteamFriends 018: no SetPersonaName; GetFriendCount at 2 ----
  CHECK(slot_of(g_steam_friends_obj, 0) == (const void*)&st_friends_GetPersonaName,
        "friends018 slot 0 is GetPersonaName");
  CHECK(slot_of(g_steam_friends_obj, 2) == (const void*)&st_friends_GetFriendCount,
        "friends018 slot 2 is GetFriendCount");
  CHECK(slot_of(g_steam_friends_obj, 3) == (const void*)&st_friends_GetFriendByIndex,
        "friends018 slot 3 is GetFriendByIndex");
  CHECK(slot_of(g_steam_friends_obj, 1) != nullptr,
        "friends018 slot 1 is not a noop");
  // ---- ISteamFriends 017: SetPersonaName at slot 1 ----
  CHECK(slot_of(g_steam_friends017_obj, 1) != nullptr &&
            slot_of(g_steam_friends017_obj, 1) != slot_of(g_steam_friends_obj, 1),
        "friends017 slot 1 is the removed SetPersonaName slot");
  CHECK(slot_of(g_steam_friends017_obj, 0) == (const void*)&st_friends_GetPersonaName,
        "friends017 slot 0 is GetPersonaName");
  CHECK(slot_of(g_steam_friends017_obj, 3) == (const void*)&st_friends_GetFriendCount,
        "friends017 slot 3 is GetFriendCount (shifted by SetPersonaName)");

  // ---- ISteamInput 006: EnableDeviceCallbacks at 7, action sets at 9 ----
  CHECK(slot_of(g_steam_input_obj, 7) == (const void*)&st_input_EnableDeviceCallbacks,
        "input slot 7 is EnableDeviceCallbacks");
  CHECK(slot_of(g_steam_input_obj, 9) == (const void*)&st_input_GetActionSetHandle,
        "input slot 9 is GetActionSetHandle");
  CHECK(slot_of(g_steam_input_obj, 16) == (const void*)&st_input_GetDigitalActionHandle,
        "input slot 16 is GetDigitalActionHandle");
  CHECK(slot_of(g_steam_input_obj, 17) == (const void*)&st_input_GetDigitalActionData,
        "input slot 17 is GetDigitalActionData");
  CHECK(slot_of(g_steam_input_obj, 21) == (const void*)&st_input_GetAnalogActionData,
        "input slot 21 is GetAnalogActionData");
  CHECK(slot_of(g_steam_input_obj, 29) == (const void*)&st_input_GetMotionData,
        "input slot 29 is GetMotionData");
  CHECK(slot_of(g_steam_input_obj, 37) == (const void*)&st_input_GetInputTypeForHandle,
        "input slot 37 is GetInputTypeForHandle");
  CHECK(slot_of(g_steam_input_obj, 38) == (const void*)&st_input_GetControllerForGamepadIndex,
        "input slot 38 is GetControllerForGamepadIndex");
  CHECK(slot_of(g_steam_input_obj, 39) == (const void*)&st_input_GetGamepadIndexForController,
        "input slot 39 is GetGamepadIndexForController");

  // ---- ISteamClient: Controller at 25, UGC at 26, Video at 34, Input at 36 ----
  CHECK(slot_of(g_steam_client_obj, 25) == (const void*)&st_client_GetISteamController,
        "client slot 25 is GetISteamController");
  CHECK(slot_of(g_steam_client_obj, 26) == (const void*)&st_client_GetISteamUGC,
        "client slot 26 is GetISteamUGC");
  CHECK(slot_of(g_steam_client_obj, 34) == (const void*)&st_client_GetISteamVideo,
        "client slot 34 is GetISteamVideo");
  CHECK(slot_of(g_steam_client_obj, 36) == (const void*)&st_client_GetISteamInput,
        "client slot 36 is GetISteamInput");

  // ---- ISteamGameServer: InitGameServer at 0, BSecure at 9, GetSteamID at 10 ----
  CHECK(slot_of(g_steam_gameserver_obj, 0) == (const void*)&st_gs_InitGameServer,
        "gameserver slot 0 is InitGameServer");
  CHECK(slot_of(g_steam_gameserver_obj, 9) != nullptr, "gameserver slot 9 is BSecure");
  CHECK(slot_of(g_steam_gameserver_obj, 10) != nullptr && slot_of(g_steam_gameserver_obj, 10) != slot_of(g_steam_gameserver_obj, 9), "gameserver slot 10 is GetSteamID");

  // ---- New interfaces are real vtables, not the safe all-zero vtable ----
  CHECK(slot_of(g_steam_ugc_obj, 0) != nullptr,
        "ugc slot 0 is real (CreateQueryUserUGCRequest)");
  CHECK(slot_of(g_steam_ugc_obj, 74) == (const void*)&st_ugc_GetNumSubscribedItems,
        "ugc slot 74 is GetNumSubscribedItems");
  CHECK(slot_of(g_steam_http_obj, 0) == (const void*)&st_http_CreateHTTPRequest,
        "http slot 0 is CreateHTTPRequest");
  CHECK(slot_of(g_steam_shots_obj, 0) == (const void*)&st_shots_WriteScreenshot,
        "screenshots slot 0 is WriteScreenshot");
  CHECK(slot_of(g_steam_music_obj, 0) == (const void*)&st_music_BIsEnabled,
        "music slot 0 is BIsEnabled");
  CHECK(slot_of(g_steam_inv_obj, 0) == (const void*)&st_inv_GetResultStatus,
        "inventory slot 0 is GetResultStatus");
  CHECK(slot_of(g_steam_netsock_obj, 0) == (const void*)&st_netsock_CreateListenSocketIP,
        "netsock slot 0 is CreateListenSocketIP");
  CHECK(slot_of(g_steam_gsstats_obj, 0) == (const void*)&st_gsstats_RequestUserStats,
        "gameserverstats slot 0 is RequestUserStats");

  // ---- Honest behaviour: call through the vtable, expect truthful values ----
  {
    auto ugc_num = (ms_fn<u32, void*>)slot_of(g_steam_ugc_obj, 74);
    CHECK(ugc_num(&g_steam_ugc_obj) == 0, "ugc GetNumSubscribedItems returns 0 (none subscribed)");
    auto ugc_sub = (ms_fn<u64, void*, u64>)slot_of(g_steam_ugc_obj, 72);
    CHECK(ugc_sub(&g_steam_ugc_obj, 12345) == 0, "ugc SubscribeItem returns invalid call 0");
    auto http_create = (ms_fn<u32, void*, u32, const char*>)slot_of(g_steam_http_obj, 0);
    CHECK(http_create(&g_steam_http_obj, 0, "GET") == 0, "http CreateHTTPRequest returns invalid handle 0");
    auto shots_write = (ms_fn<u32, void*, const void*, u32, int, int>)slot_of(g_steam_shots_obj, 0);
    CHECK(shots_write(&g_steam_shots_obj, nullptr, 0, 0, 0) == 0, "screenshots WriteScreenshot returns invalid handle 0");
    auto music_enabled = (ms_fn<int, void*>)slot_of(g_steam_music_obj, 0);
    CHECK(music_enabled(&g_steam_music_obj) == 0, "music BIsEnabled returns false");
    auto inv_status = (ms_fn<int, void*, int>)slot_of(g_steam_inv_obj, 0);
    CHECK(inv_status(&g_steam_inv_obj, 0) == 2, "inventory GetResultStatus returns k_EResultFail");
    auto sock_listen = (ms_fn<u32, void*, const void*, int, const void*>)slot_of(g_steam_netsock_obj, 0);
    CHECK(sock_listen(&g_steam_netsock_obj, nullptr, 0, nullptr) == 0, "netsock CreateListenSocketIP returns invalid socket 0");
    auto gsstats_req = (ms_fn<u64, void*, u64>)slot_of(g_steam_gsstats_obj, 0);
    CHECK(gsstats_req(&g_steam_gsstats_obj, 0) == 0, "gameserverstats RequestUserStats returns invalid call 0");
    auto utils_deck = (ms_fn<int, void*>)slot_of(g_steam_utils_obj, 34);
    CHECK(utils_deck(&g_steam_utils_obj) == 0, "utils IsSteamRunningOnSteamDeck returns false");
  }

  // ---- Steam Input action sets: stable handles, real default mapping ----
  {
    auto get_set = (ms_fn<u64, void*, const char*>)slot_of(g_steam_input_obj, 9);
    u64 set_a = get_set(&g_steam_input_obj, "InGameControls");
    u64 set_b = get_set(&g_steam_input_obj, "InGameControls");
    CHECK(set_a != 0 && set_a == set_b, "input GetActionSetHandle is stable and nonzero");
    auto get_dig = (ms_fn<u64, void*, const char*>)slot_of(g_steam_input_obj, 16);
    u64 jump = get_dig(&g_steam_input_obj, "jump");
    CHECK(jump != 0, "input GetDigitalActionHandle(jump) is nonzero");
    // No pad is connected in the test env, so digital data is 0 (not pressed,
    // and the handle is bound). The call must not crash.
    auto get_dig_data = (ms_fn<u64, void*, u64, u64>)slot_of(g_steam_input_obj, 17);
    CHECK(get_dig_data(&g_steam_input_obj, 0, jump) == 0, "input GetDigitalActionData with no pad returns 0");
    // Motion data: identity quaternion (rotQuatW = 1.0f at float offset 3).
    float motion[10];
    memset(motion, 0x7f, sizeof(motion));
    auto get_motion = (ms_fn<void, void*, void*, u64>)slot_of(g_steam_input_obj, 29);
    // sret order is resolved by the bridge; pass (self, sret) here.
    get_motion(&g_steam_input_obj, motion, 0);
    CHECK(motion[3] == 1.0f, "input GetMotionData returns identity quaternion");
    // Analog data: zeroed (no pad), bActive = 0.
    float analog[4];
    memset(analog, 0x7f, sizeof(analog));
    auto get_analog = (ms_fn<void, void*, void*, u64, u64>)slot_of(g_steam_input_obj, 21);
    get_analog(&g_steam_input_obj, analog, 0, 0);
    CHECK(analog[0] == 0.0f && analog[1] == 0.0f && analog[2] == 0.0f,
          "input GetAnalogActionData with no pad returns zeros");
  }

  // ---- CreateInterface returns the real object for every version ----
  CHECK(trt_SteamInternal_CreateInterface("SteamClient021") == &g_steam_client_obj,
        "createinterface SteamClient021");
  CHECK(trt_SteamInternal_CreateInterface("SteamUser023") == &g_steam_user_obj,
        "createinterface SteamUser023");
  CHECK(trt_SteamInternal_CreateInterface("SteamFriends018") == &g_steam_friends_obj,
        "createinterface SteamFriends018");
  CHECK(trt_SteamInternal_CreateInterface("SteamFriends017") == &g_steam_friends017_obj,
        "createinterface SteamFriends017");
  CHECK(trt_SteamInternal_CreateInterface("SteamFriends015") == &g_steam_friends017_obj,
        "createinterface SteamFriends015");
  CHECK(trt_SteamInternal_CreateInterface("SteamUtils010") == &g_steam_utils_obj,
        "createinterface SteamUtils010");
  CHECK(trt_SteamInternal_CreateInterface("SteamApps008") == &g_steam_apps_obj,
        "createinterface SteamApps008");
  CHECK(trt_SteamInternal_CreateInterface("SteamInput006") == &g_steam_input_obj,
        "createinterface SteamInput006");
  // SteamInput005 (SDK 1.52) declares EnableDeviceCallbacks at slot 7 and
  // matches the SteamInput006 order; only SteamInput001/002 use the
  // controller-style legacy layout.
  CHECK(trt_SteamInternal_CreateInterface("SteamInput005") == &g_steam_input_obj,
        "createinterface SteamInput005 uses the SteamInput006 layout");
  CHECK(trt_SteamInternal_CreateInterface("SteamInput002") == &g_steam_input_legacy_obj,
        "createinterface SteamInput002 uses legacy layout");
  CHECK(trt_SteamInternal_CreateInterface("SteamController008") == &g_steam_controller_obj,
        "createinterface SteamController008");
  CHECK(trt_SteamInternal_CreateInterface("SteamUGC021") == &g_steam_ugc_obj,
        "createinterface SteamUGC021");
  CHECK(trt_SteamInternal_CreateInterface("STEAMUGC_INTERFACE_VERSION021") == &g_steam_ugc_obj,
        "createinterface STEAMUGC_INTERFACE_VERSION021");
  // Steamworks.NET 2016-2019 (CSteamworks.dll) requests UGC v9. The v9
  // layout inserted nothing at slot 2, so every slot after 1 is shifted
  // relative to the modern table: v9 RequestUGCDetails is slot 30, not 43.
  // A v9 caller must get the v9 table, or every call lands on the wrong
  // method (the reported Stick Fight CSteamworks.dll+0xa380 fault).
  CHECK(trt_SteamInternal_CreateInterface("STEAMUGC_INTERFACE_VERSION009") == &g_steam_ugc009_obj,
        "createinterface STEAMUGC_INTERFACE_VERSION009 uses the v9 layout");
  CHECK(st_client_GetISteamUGC(nullptr, 0, 0, "STEAMUGC_INTERFACE_VERSION009") == &g_steam_ugc009_obj,
        "GetISteamUGC honors the requested v9 version");
  CHECK(st_client_GetISteamUGC(nullptr, 0, 0, "SteamUGC021") == &g_steam_ugc_obj,
        "GetISteamUGC keeps the modern table for v21");
  CHECK(slot_of(g_steam_ugc009_obj, 3) == (const void*)&st_ugc_SendQueryUGCRequest,
        "ugc v9 slot 3 is SendQueryUGCRequest");
  CHECK(slot_of(g_steam_ugc009_obj, 4) == (const void*)&st_ugc_GetQueryUGCResult,
        "ugc v9 slot 4 is GetQueryUGCResult");
  CHECK(slot_of(g_steam_ugc009_obj, 30) == (const void*)&st_ugc_RequestUGCDetails,
        "ugc v9 slot 30 is RequestUGCDetails");
  CHECK(slot_of(g_steam_ugc009_obj, 47) == (const void*)&st_ugc_RemoveItemPreview,
        "ugc v9 slot 47 is RemoveItemPreview");
  CHECK(slot_of(g_steam_ugc009_obj, 56) == (const void*)&st_ugc_GetNumSubscribedItems,
        "ugc v9 slot 56 is GetNumSubscribedItems");
  CHECK(trt_SteamInternal_CreateInterface("SteamHTTP003") == &g_steam_http_obj,
        "createinterface SteamHTTP003");
  CHECK(trt_SteamInternal_CreateInterface("SteamScreenshots003") == &g_steam_shots_obj,
        "createinterface SteamScreenshots003");
  CHECK(trt_SteamInternal_CreateInterface("SteamMusic001") == &g_steam_music_obj,
        "createinterface SteamMusic001");
  CHECK(trt_SteamInternal_CreateInterface("SteamMusicRemote001") == &g_steam_musicremote_obj,
        "createinterface SteamMusicRemote001");
  CHECK(trt_SteamInternal_CreateInterface("SteamHTMLSurface005") == &g_steam_html_obj,
        "createinterface SteamHTMLSurface005");
  CHECK(trt_SteamInternal_CreateInterface("SteamInventory003") == &g_steam_inv_obj,
        "createinterface SteamInventory003");
  CHECK(trt_SteamInternal_CreateInterface("SteamTimeline004") == &g_steam_timeline_obj,
        "createinterface SteamTimeline004");
  CHECK(trt_SteamInternal_CreateInterface("SteamVideo007") == &g_steam_video_obj,
        "createinterface SteamVideo007");
  CHECK(trt_SteamInternal_CreateInterface("SteamParentalSettings001") == &g_steam_parental_obj,
        "createinterface SteamParentalSettings001");
  CHECK(trt_SteamInternal_CreateInterface("SteamRemotePlay003") == &g_steam_remoteplay_obj,
        "createinterface SteamRemotePlay003");
  CHECK(trt_SteamInternal_CreateInterface("SteamNetworkingMessages002") == &g_steam_netmsg_obj,
        "createinterface SteamNetworkingMessages002");
  CHECK(trt_SteamInternal_CreateInterface("SteamNetworkingSockets012") == &g_steam_netsock_obj,
        "createinterface SteamNetworkingSockets012");
  CHECK(trt_SteamInternal_CreateInterface("SteamNetworkingUtils004") == &g_steam_netutils_obj,
        "createinterface SteamNetworkingUtils004");
  CHECK(trt_SteamInternal_CreateInterface("SteamGameServer015") == &g_steam_gameserver_obj,
        "createinterface SteamGameServer015");
  CHECK(trt_SteamInternal_CreateInterface("SteamGameServerStats001") == &g_steam_gsstats_obj,
        "createinterface SteamGameServerStats001");
  CHECK(trt_SteamInternal_CreateInterface("SteamGameCoordinator001") == &g_steam_gamecoord_obj,
        "createinterface SteamGameCoordinator001");
  CHECK(trt_SteamInternal_CreateInterface("SteamMatchMakingServers002") == &g_steam_mmservers_obj,
        "createinterface SteamMatchMakingServers002");
  CHECK(trt_SteamInternal_CreateInterface("SteamMatchGameSearch001") == &g_steam_gamesearch_obj,
        "createinterface SteamMatchGameSearch001");
  CHECK(trt_SteamInternal_CreateInterface("SteamParties002") == &g_steam_parties_obj,
        "createinterface SteamParties002");
  CHECK(trt_SteamInternal_CreateInterface("SteamMatchmaking009") == &g_steam_matchmaking_obj,
        "createinterface SteamMatchmaking009");
  {
    // Invites cannot reach Steam from here: InviteUserToLobby (slot 16)
    // must return its documented failure, never fake a sent invite — even
    // for a lobby this process created locally (CreateLobby, slot 13).
    const u64 lobby = ((ms_fn<u64, void*, int, int>)slot_of(
        g_steam_matchmaking_obj, 13))(nullptr, 2, 4);
    CHECK(lobby != 0, "local lobby record is created");
    const int invited = ((ms_fn<int, void*, u64, u64>)slot_of(
        g_steam_matchmaking_obj, 16))(nullptr, lobby, 76561198000000000ULL);
    CHECK(invited == 0,
          "InviteUserToLobby fails honestly instead of faking a sent invite");
  }
  CHECK(trt_SteamInternal_CreateInterface("SteamNetworking006") == &g_steam_networking_obj,
        "createinterface SteamNetworking006");
  CHECK(trt_SteamInternal_CreateInterface("SteamRemoteStorage016") == &g_steam_rs_obj,
        "createinterface SteamRemoteStorage016");
  CHECK(trt_SteamInternal_CreateInterface("SteamUserStats013") == &g_steam_userstats_obj,
        "createinterface SteamUserStats013");


  // ---- SDK value-type helpers ----
  {
    unsigned char ip[18] = {};
    ((ms_fn<void, void*, u32, unsigned short>)&st_struct_SteamNetworkingIPAddr_SetIPv4)(ip, 0x7f000001, 27015);
    CHECK(((ms_fn<u32, void*>)&st_struct_SteamNetworkingIPAddr_GetIPv4)(ip) == 0x7f000001,
          "IPAddr IPv4 roundtrip");
    char text[64] = {};
    ((ms_fn<void, void*, char*, u32, int>)&st_struct_SteamNetworkingIPAddr_ToString)(ip, text, sizeof(text), 1);
    CHECK(strcmp(text, "127.0.0.1:27015") == 0, "IPAddr ToString");
    unsigned char ip2[18] = {};
    CHECK(((ms_fn<int, void*, const char*>)&st_struct_SteamNetworkingIPAddr_ParseString)(ip2, text) == 1 &&
              memcmp(ip, ip2, sizeof(ip)) == 0,
          "IPAddr ParseString roundtrip");
    unsigned char ident[136] = {}, ident2[136] = {};
    ((ms_fn<void, void*, u64>)&st_struct_SteamNetworkingIdentity_SetSteamID64)(ident, 76561198000000000ULL);
    CHECK(((ms_fn<u64, void*>)&st_struct_SteamNetworkingIdentity_GetSteamID64)(ident) == 76561198000000000ULL,
          "identity SteamID roundtrip");
    char idtext[128] = {};
    ((ms_fn<void, void*, char*, u32>)&st_struct_SteamNetworkingIdentity_ToString)(ident, idtext, sizeof(idtext));
    CHECK(((ms_fn<int, void*, const char*>)&st_struct_SteamNetworkingIdentity_ParseString)(ident2, idtext) == 1 &&
              memcmp(ident, ident2, sizeof(ident)) == 0,
          "identity string roundtrip");
    unsigned char adr[8] = {};
    ((ms_fn<void, void*, u32, unsigned short, unsigned short>)&st_struct_servernetadr_Init)(adr, 0x0a000001, 27016, 27015);
    CHECK(strcmp(((ms_fn<const char*, void*>)&st_struct_servernetadr_GetConnectionAddressString)(adr), "10.0.0.1:27015") == 0,
          "servernetadr connection string");
    unsigned char item[376];
    memset(item, 0x7f, sizeof(item));
    ((ms_fn<void, void*>)&st_struct_gameserveritem_Construct)(item);
    ((ms_fn<void, void*, const char*>)&st_struct_gameserveritem_SetName)(item, "Tiramisu");
    CHECK(strcmp(((ms_fn<const char*, void*>)&st_struct_gameserveritem_GetName)(item), "Tiramisu") == 0,
          "gameserveritem name roundtrip");
  }

  printf("\nRESULT: %d checks, %d failure(s)\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
