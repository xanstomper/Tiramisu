// tiramisu/tests/test_steam_flat_api.cpp
// Steamworks.NET (CSteamworks.dll) flat C API hardening.
//
// CSteamworks.dll resolves the SDK's versioned interface accessors
// (SteamAPI_Steam*_v0XX) through the flat export table. A name the bridge
// does not export is a null function pointer the guest calls, which lands as
// 0xC0000005 inside CSteamworks.dll (issue #32, Stick Fight). These checks
// prove every versioned accessor in SDK 1.42..1.60 resolves and returns the
// interface object whose layout matches that version, and that the AppID is
// provisioned from SteamAppId/SteamGameId or steam_appid.txt before entry.
#include "../src/trt/bridge_steam.h"
#include "../src/trt/trt.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>

static int failures = 0;
static int checks = 0;

#define CHECK(cond, what)                                            \
  do {                                                               \
    ++checks;                                                        \
    if (cond) {                                                      \
      printf("PASS %s\n", what);                                     \
    } else {                                                         \
      printf("FAIL %s (%s:%d)\n", what, __FILE__, __LINE__);         \
      ++failures;                                                    \
    }                                                                \
  } while (0)

extern "C" {
int trt_bridge_register_steam(void);
void* trt_steam_lookup_export(const char* name);
u32 trt_steam_resolve_appid(void);
void trt_steam_set_appid(u32 app_id);
void* trt_SteamInternal_CreateInterface(const char* version);
}

namespace {
using accessor_fn = void* (__attribute__((ms_abi))*)(void);

void* call_accessor(const char* name) {
  accessor_fn fn = (accessor_fn)trt_steam_lookup_export(name);
  return fn ? fn() : nullptr;
}
}  // namespace

int main() {
  CHECK(trt_bridge_register_steam() == 0, "steam bridge registers");

  // ---- Every versioned accessor a Steamworks.NET build may import ----
  struct {
    const char* name;
    const void* expect;
  } const accessors[] = {
      {"SteamAPI_SteamUser_v019", &g_steam_user_obj},
      {"SteamAPI_SteamUser_v020", &g_steam_user_obj},
      {"SteamAPI_SteamUser_v021", &g_steam_user_obj},
      {"SteamAPI_SteamUser_v022", &g_steam_user_obj},
      {"SteamAPI_SteamUser_v023", &g_steam_user_obj},
      {"SteamAPI_SteamApps_v007", &g_steam_apps_obj},
      {"SteamAPI_SteamApps_v008", &g_steam_apps_obj},
      {"SteamAPI_SteamApps_v009", &g_steam_apps_obj},
      {"SteamAPI_SteamUtils_v008", &g_steam_utils_obj},
      {"SteamAPI_SteamUtils_v009", &g_steam_utils_obj},
      {"SteamAPI_SteamUtils_v010", &g_steam_utils_obj},
      {"SteamAPI_SteamFriends_v015", &g_steam_friends017_obj},
      {"SteamAPI_SteamFriends_v016", &g_steam_friends017_obj},
      {"SteamAPI_SteamFriends_v017", &g_steam_friends017_obj},
      {"SteamAPI_SteamFriends_v018", &g_steam_friends_obj},
      {"SteamAPI_SteamUserStats_v011", &g_steam_userstats012_obj},
      {"SteamAPI_SteamUserStats_v012", &g_steam_userstats012_obj},
      {"SteamAPI_SteamUserStats_v013", &g_steam_userstats_obj},
      {"SteamAPI_SteamRemoteStorage_v014", &g_steam_rs_obj},
      {"SteamAPI_SteamRemoteStorage_v015", &g_steam_rs_obj},
      {"SteamAPI_SteamRemoteStorage_v016", &g_steam_rs_obj},
      {"SteamAPI_SteamInput_v001", &g_steam_input_legacy_obj},
      {"SteamAPI_SteamInput_v002", &g_steam_input_legacy_obj},
      {"SteamAPI_SteamInput_v003", &g_steam_input_obj},
      {"SteamAPI_SteamInput_v004", &g_steam_input_obj},
      {"SteamAPI_SteamInput_v005", &g_steam_input_obj},
      {"SteamAPI_SteamInput_v006", &g_steam_input_obj},
      {"SteamAPI_SteamNetworkingSockets_SteamAPI_v008", &g_steam_netsock_obj},
      {"SteamAPI_SteamNetworkingSockets_SteamAPI_v009", &g_steam_netsock_obj},
      {"SteamAPI_SteamNetworkingSockets_SteamAPI_v010", &g_steam_netsock_obj},
      {"SteamAPI_SteamNetworkingSockets_SteamAPI_v011", &g_steam_netsock_obj},
      {"SteamAPI_SteamNetworkingSockets_SteamAPI_v012", &g_steam_netsock_obj},
      {"SteamAPI_SteamNetworkingUtils_SteamAPI_v003", &g_steam_netutils_obj},
      {"SteamAPI_SteamNetworkingUtils_SteamAPI_v004", &g_steam_netutils_obj},
      {"SteamAPI_SteamMatchmaking_v009", &g_steam_matchmaking_obj},
      {"SteamAPI_SteamParties_v002", &g_steam_parties_obj},
      {"SteamAPI_SteamScreenshots_v003", &g_steam_shots_obj},
      {"SteamAPI_SteamHTTP_v003", &g_steam_http_obj},
      {"SteamAPI_SteamUGC_v021", &g_steam_ugc_obj},
  };
  for (const auto& a : accessors) {
    const void* got = call_accessor(a.name);
    CHECK(got == a.expect, a.name);
  }

  // ---- CreateInterface agrees with the flat accessors ----
  CHECK(trt_SteamInternal_CreateInterface("SteamUser022") == &g_steam_user_obj,
        "createinterface SteamUser022");
  CHECK(trt_SteamInternal_CreateInterface("SteamFriends016") ==
            &g_steam_friends017_obj,
        "createinterface SteamFriends016");
  CHECK(trt_SteamInternal_CreateInterface("SteamRemoteStorage015") ==
            &g_steam_rs_obj,
        "createinterface SteamRemoteStorage015");
  CHECK(trt_SteamInternal_CreateInterface("SteamInput003") ==
            &g_steam_input_obj,
        "createinterface SteamInput003");
  CHECK(trt_SteamInternal_CreateInterface("SteamInput004") ==
            &g_steam_input_obj,
        "createinterface SteamInput004");
  CHECK(trt_SteamInternal_CreateInterface("SteamNetworkingSockets008") ==
            &g_steam_netsock_obj,
        "createinterface SteamNetworkingSockets008");
  CHECK(trt_SteamInternal_CreateInterface("SteamNetworkingUtils003") ==
            &g_steam_netutils_obj,
        "createinterface SteamNetworkingUtils003");

  // ---- AppID provisioning: env first ----
  unsetenv("TIRAMISU_GAME_DIR");
  unsetenv("TIRAMISU_EXE_DIR");
  trt_steam_set_appid(0);
  setenv("SteamAppId", "480", 1);  // Spacewar placeholder is not adopted
  CHECK(trt_steam_resolve_appid() == 0,
        "Spacewar (480) placeholder is rejected");
  setenv("SteamAppId", "620", 1);
  CHECK(trt_steam_resolve_appid() == 620,
        "SteamAppId env is resolved");
  CHECK(std::strcmp(getenv("SteamGameId"), "620") == 0,
        "SteamGameId is published for child processes");

  // ---- AppID provisioning: steam_appid.txt in the game dir ----
  char tmpl[] = "/tmp/trt-steam-appid-XXXXXX";
  char* dir = mkdtemp(tmpl);
  CHECK(dir != nullptr, "temp game dir created");
  if (dir) {
    char path[256];
    std::snprintf(path, sizeof(path), "%s/steam_appid.txt", dir);
    FILE* f = std::fopen(path, "wb");
    if (f) {
      std::fputs("  374320\n", f);
      std::fclose(f);
    }
    unsetenv("SteamAppId");
    unsetenv("SteamGameId");
    trt_steam_set_appid(0);
    setenv("TIRAMISU_GAME_DIR", dir, 1);
    CHECK(trt_steam_resolve_appid() == 374320,
          "steam_appid.txt in the game dir is resolved (whitespace trimmed)");

    // ---- AppID provisioning: exe-dir fallback ----
    unsetenv("TIRAMISU_GAME_DIR");
    trt_steam_set_appid(0);
    setenv("TIRAMISU_EXE_DIR", dir, 1);
    CHECK(trt_steam_resolve_appid() == 374320,
          "steam_appid.txt falls back to the exe dir");
    unsetenv("TIRAMISU_EXE_DIR");

    std::remove(path);
    rmdir(dir);
  }

  // ---- An already-installed AppID is not clobbered ----
  trt_steam_set_appid(730);
  setenv("SteamAppId", "999", 1);
  CHECK(trt_steam_resolve_appid() == 730,
        "an already-installed AppID wins over the environment");

  printf("\nRESULT: %d checks, %d failure(s)\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
