// tiramisu/tests/test_settings.cpp
// Offline gate for the host settings layer: INI round-trip, clamping,
// unknown-key tolerance, and the bridge-facing getters the trt layer calls.
// The trt bridge hooks (trt_GetVersionExW etc.) declare these weak, so the
// real implementations here must be picked up when linked together.
#include "../src/host/settings.h"
#include "../src/trt/quality_policy.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg)                                            \
  do {                                                              \
    if (cond) {                                                     \
      ++g_pass;                                                     \
      printf("  ok: %s\n", (msg));                                  \
    } else {                                                        \
      ++g_fail;                                                     \
      printf("  FAIL: %s (line %d)\n", (msg), __LINE__);            \
    }                                                               \
  } while (0)

static std::string read_file(const std::string& p) {
  FILE* f = fopen(p.c_str(), "rb");
  if (!f) return {};
  char buf[4096];
  size_t n = fread(buf, 1, sizeof(buf), f);
  fclose(f);
  return std::string(buf, n);
}

int main() {
  printf("=== Host Settings: persist, clamp, bridge hooks ===\n");

#ifdef _WIN32
  char tmpdir[MAX_PATH];
  GetTempPathA(MAX_PATH, tmpdir);
  const std::string root = std::string(tmpdir) + "trt_settings_test";
  _mkdir(root.c_str());
#else
  const std::string root = "/tmp/opencode/trt_settings_test";
  mkdir(root.c_str(), 0755);
#endif

  // 1. defaults when no file exists
  longan::settings_load(root);
  const auto d = longan::settings_get();
  CHECK(d.auto_launch.empty(), "defaults with no settings.ini has empty auto_launch");
  CHECK(d.mouse_speed == 50 && d.wheel_speed == 50 && d.pad_vibration &&
            d.write_watch && d.os_major == 10 && d.os_build == 19045 &&
            d.default_input == "auto" && d.log_lines == 14 &&
            d.deferred_vmem_threshold_mb == 16 && !d.startup_animation,
        "defaults with no settings.ini present");

  CHECK(d.theme_preset == 0 && d.bg_style == 0 && d.bg_motion,
        "new profiles use Champagne and animated Waves");

  // 2. store -> save -> load round-trip
  longan::host_settings s{};
  s.auto_launch = "Sekiro";
  s.default_input = "pad2kbm";
  s.mouse_speed = 88;
  s.wheel_speed = 12;
  s.pad_vibration = false;
  s.os_major = 10;
  s.os_minor = 0;
  s.os_build = 22000;
  s.win11_personality = true;
  s.write_watch = false;
  s.steam_auth = false;
  s.show_qr = false;
  s.startup_animation = true;
  s.theme_preset = 8;
  s.bg_style = 2;
  s.bg_motion = false;
  s.title_background = 1;
  s.art_drift = s.art_accent = s.idle_gallery = s.quick_intro = false;
  s.nav_haptics = true;
  s.art_dim = 30;
  s.sound_pack = 1;
  s.clock_24h=true;
  s.menu_volume=40;
  s.idle_seconds=90;
  s.mods_enabled=false;
  s.dev_drive_games=false;
  s.tfx_disable_depth=s.tfx_disable_hud=s.tfx_disable_camera=true;
  s.log_lines = 30;
  s.deferred_vmem_threshold_mb = 32;
  longan::settings_store(s, root);
  const auto appearance=longan::dashboard_preferences_get();
  CHECK(appearance.preset==longan::trt_settings_theme_preset() &&
        appearance.background==longan::trt_settings_bg_style() &&
        appearance.brightness==longan::trt_settings_bg_brightness() &&
        !appearance.animate && !appearance.drift && appearance.titles==1 && appearance.dim==30,
        "dashboard frame snapshot agrees with settings");
  CHECK(read_file(root + "/settings.ini").find("mouse_speed=88") !=
            std::string::npos,
        "settings.ini written");
  longan::settings_load(root);
  const auto r = longan::settings_get();
  CHECK(r.auto_launch == "Sekiro", "round-trip restores auto_launch");
  CHECK(r.default_input == "pad2kbm" && r.mouse_speed == 88 &&
            r.wheel_speed == 12 && !r.pad_vibration && !r.write_watch &&
            !r.steam_auth && !r.show_qr && r.log_lines == 30 &&
            r.win11_personality && r.deferred_vmem_threshold_mb == 32 && r.startup_animation,
        "round-trip restores every field");

  CHECK(!r.art_drift && !r.art_accent && !r.idle_gallery && !r.quick_intro &&
        r.nav_haptics && r.art_dim == 30 && r.sound_pack == 1, "console options persist");
  CHECK(r.title_background == 1, "title banner survives save with motion disabled");
  {
    longan::host_settings art{};
    CHECK(art.title_background == 2, "full-screen art defaults on");
    CHECK(longan::apply_dashboard_settings(R"({"title_background":"Off","bg_motion":true})",art)
        && art.title_background == 0 && art.bg_motion, "independent wallpaper and theme switches");
    CHECK(longan::apply_dashboard_settings(R"({"title_background":"Full screen","bg_motion":false})",art)
        && art.title_background == 2 && !art.bg_motion, "still wallpaper via web");
    CHECK(longan::dashboard_settings_json(art).find("\"title_background\":2") != std::string::npos,
          "web response includes art preference");
    CHECK(!longan::apply_dashboard_settings(R"({"title_background":"oops"})",art)
        && art.title_background == 2, "reject unknown modes");
    art.apply_ini("sound_pack=99\nart_dim=-8\n");
    CHECK(art.sound_pack==2 && !art.art_dim, "clamp sound and dimming");
    art.apply_ini("title_background=-1\n");
    CHECK(art.title_background == 0, "invalid negative wallpaper setting clamped");
  }
  CHECK(r.clock_24h && r.menu_volume==40 && r.idle_seconds==90 && !r.mods_enabled &&
        !r.dev_drive_games && r.tfx_disable_depth && r.tfx_disable_hud && r.tfx_disable_camera,
        "expanded console settings survive reload");
  CHECK(appearance.clock_24h && appearance.menu_volume==40 && appearance.idle_seconds==90 &&
        !appearance.show_qr, "live console options match saved values");
  CHECK(r.theme_preset == 8 && r.bg_style == 2 && !r.bg_motion,
        "existing Graphite and reduced background motion preferences survive reload");

  {
    auto holiday=s;
    CHECK(longan::apply_dashboard_settings(R"({"theme_preset":"Christmas"})",holiday) &&
          holiday.theme_preset==longan::christmas_theme, "Christmas selectable by name");
    CHECK(longan::settings_store(holiday,root), "write Christmas theme");
    longan::settings_load(root);
    CHECK(longan::dashboard_preferences_get().preset==9 && !longan::dashboard_preferences_get().animate &&
          std::string(longan::trt_theme_at(9).name)=="Christmas", "Christmas persists with snow off");
    for (const int id : {longan::halloween_theme,longan::midnight_theme,longan::aurora_theme}) {
      const std::string patch=std::string("{\"theme_preset\":\"")+longan::trt_theme_at(id).name+
                              "\",\"bg_style\":\"Custom wallpaper\"}";
      CHECK(longan::apply_dashboard_settings(patch,holiday) && holiday.theme_preset==id &&
            holiday.bg_style==longan::custom_wallpaper, "seasonal theme and custom wallpaper selectable");
      CHECK(longan::settings_store(holiday,root), "save theme and wallpaper choice");
      longan::settings_load(root);
      CHECK(longan::dashboard_preferences_get().preset==id &&
            longan::dashboard_preferences_get().background==longan::custom_wallpaper,
            "seasonal theme and wallpaper choice persist");
    }
    longan::settings_store(s,root);
  }

  // 3. bridge getters see the same values
  int mj = 0, mn = 0, bd = 0;
  longan::trt_settings_os(&mj, &mn, &bd);
  CHECK(mj == 10 && mn == 0 && bd == 22000,
        "trt_settings_os reports stored (Win11) build");
  CHECK(longan::trt_settings_write_watch() == false,
        "trt_settings_write_watch reports stored false");
  CHECK(longan::trt_settings_pad_vibration() == false,
        "trt_settings_pad_vibration reports stored false");
  CHECK(longan::trt_settings_deferred_vmem_threshold_mb() == 32,
        "trt_settings_deferred_vmem_threshold_mb reports stored value");

  // 4. partial INI: unknown keys ignored, missing keys keep defaults
  {
    FILE* f = fopen((root + "/settings.ini").c_str(), "wb");
    fputs("# comment\nmouse_speed=33\nfuture_key=whatever\nwheel_speed=66\n",
          f);
    fclose(f);
  }
  const int applied = longan::settings_load(root);
  CHECK(applied == 2, "partial ini counts recognized keys only");
  CHECK(longan::settings_get().mouse_speed == 33 &&
            longan::settings_get().wheel_speed == 66,
        "partial ini values applied");
  CHECK(longan::settings_get().default_input == "auto" &&
            !longan::settings_get().startup_animation,
        "missing keys restore built-in defaults");

  // 5. clamping on apply and on store
  longan::host_settings wild{};
  wild.mouse_speed = -5;
  wild.wheel_speed = 5000;
  wild.log_lines = 9999;
  wild.idle_seconds=300;
  wild.menu_volume=-5;
  wild.os_major = 99;
  wild.default_input = "bogus";
  longan::settings_store(wild, root);
  const auto c = longan::settings_get();
  CHECK(c.mouse_speed == 1 && c.wheel_speed == 100 && c.log_lines == 40 && c.idle_seconds==120 && c.menu_volume==0 &&
            c.os_major == 12 && c.default_input == "auto",
        "store clamps out-of-range values and bad choices");

  // 6. per-title launch args survive the global file round-trip
  {
    longan::host_settings a{};
    a.launch_args = "-windowed -novsync";
    longan::settings_store(a, root);
    longan::settings_load(root);
    CHECK(longan::settings_get().launch_args == "-windowed -novsync",
          "launch_args round-trips through settings.ini");
    CHECK(read_file(root + "/settings.ini").find("launch_args=-windowed") !=
              std::string::npos,
          "launch_args is written out for the dashboard to edit");
  }

  // 7. per-title profile: writable overrides and launch isolation
  {
    const std::string game = root + "/game";
    const std::string titles = root + "/titles";
    // the stub writer creates the directories for us (portable)
    CHECK(longan::settings_write_profile_stub(titles, "demo") == 1,
          "starter profile written to the per-title store");
    {
      FILE* f = fopen((titles + "/tiramisu.profile.ini").c_str(), "wb");
      fputs("launch_args=-d3d11\nframe_rate_cap=30\n", f);
      fclose(f);
    }
    const int n = longan::settings_load_profile(game, titles);
    CHECK(n >= 2 && longan::settings_get().launch_args == "-d3d11" &&
              longan::settings_get().frame_rate_cap == 30,
          "profile in the per-title store overrides global settings");
    // A shipped profile may supply defaults for a read-only game folder.
    CHECK(longan::settings_write_profile_stub(game, "game") == 1,
          "starter profile written beside the exe");
    CHECK(longan::settings_write_profile_stub(titles, "demo") == 0,
          "an existing per-title profile is never overwritten");
    {
      FILE* f = fopen((game + "/tiramisu.profile.ini").c_str(), "wb");
      fputs("launch_args=\"-dx12 -fullscreen\"\ntexture_quality=1\n", f);
      fclose(f);
    }
    longan::settings_load_profile(game, titles);
    CHECK(longan::settings_get().launch_args == "-d3d11" &&
              longan::settings_get().texture_quality == 1,
          "user profile overrides the shipped launch arguments");
    auto saved = longan::settings_get_global();
    CHECK(saved.frame_rate_cap != 30 && saved.launch_args == "-windowed -novsync",
          "global settings editor excludes the active profile");
    const auto expected_cap = saved.frame_rate_cap;
    saved.audio_buffer_ms = 1000;
    CHECK(longan::settings_store(saved, root) &&
              longan::settings_get().frame_rate_cap == 30 &&
              longan::settings_get().audio_buffer_ms == 50,
          "saving defaults validates values and keeps the current profile");
    longan::settings_clear_profile();
    CHECK(longan::settings_get().frame_rate_cap == expected_cap &&
              longan::settings_get().launch_args == "-windowed -novsync",
          "clearing a profile restores the saved launch defaults");
    const auto left = longan::settings_title_profile_dir(root, "games/A/demo");
    const auto right = longan::settings_title_profile_dir(root, "games/B/demo");
    CHECK(left != right && longan::settings_write_user_profile(left, "mouse_speed=4\n") &&
              longan::settings_read_user_profile(right).empty(),
          "same-named games have separate user profiles");
    CHECK(!longan::settings_store(saved, root + "/missing") &&
              longan::settings_get_global().audio_buffer_ms == 50,
          "failed save leaves the last successfully saved settings active");
  }

  // 8. garbage ini never fatal
  {
    FILE* f = fopen((root + "/settings.ini").c_str(), "wb");
    fputs("===\nnoequals\n=\nmouse_speed=20\n", f);
    fclose(f);
  }
  longan::settings_load(root);
  CHECK(longan::settings_get().mouse_speed == 20,
        "garbage lines skipped, valid line still applied");

  // 9. required_services: persisted, and a typo surfaced instead of ignored
  {
    longan::host_settings s = longan::settings_get();
    s.required_services = "xinput,wasapi,steam";
    longan::settings_store(s, root);
    std::string ini;
    if (FILE* f = fopen((root + "/settings.ini").c_str(), "rb")) {
      char buf[1024];
      size_t n;
      while ((n = fread(buf, 1, sizeof(buf), f)) > 0) ini.append(buf, n);
      fclose(f);
    }
    CHECK(ini.find("required_services=xinput,wasapi,steam") != std::string::npos,
          "required_services is written out for the dashboard to edit");
    CHECK(longan::settings_unknown_services("xinput,steam") == 0,
          "known required services produce no warning");
    std::string unknown;
    CHECK(longan::settings_unknown_services("xinput,gamepass", &unknown) == 1 &&
              unknown == "gamepass",
          "an unrecognised required service is reported by name");
    CHECK(longan::settings_unknown_services("", &unknown) == 0 && unknown.empty(),
          "an empty service list is not a warning");
  }

  // 10. environment overrides beat the file and clamp like the ini does
  {
    FILE* f = fopen((root + "/settings.ini").c_str(), "wb");
    fputs("frame_rate_cap=45\nlaunch_args=--from-file\n", f);
    fclose(f);
    setenv("TIRAMISU_FRAME_RATE_CAP", "30", 1);
    setenv("TIRAMISU_MOUSE_SPEED", "9999", 1);
    setenv("TIRAMISU_LAUNCH_ARGS", "-windowed", 1);
    const int applied = longan::settings_load(root);
    CHECK(applied >= 3 && longan::settings_get().frame_rate_cap == 30,
          "env override beats settings.ini");
    CHECK(longan::settings_get().mouse_speed == 100,
          "a bad env value clamps instead of poisoning the session");
    CHECK(longan::settings_get().launch_args == "-windowed",
          "env override supplies launch arguments");
    unsetenv("TIRAMISU_FRAME_RATE_CAP");
    unsetenv("TIRAMISU_MOUSE_SPEED");
    unsetenv("TIRAMISU_LAUNCH_ARGS");
    longan::settings_load(root);
    CHECK(longan::settings_get().frame_rate_cap == 45 &&
              longan::settings_get().launch_args == "--from-file",
          "clearing the env override restores the file values");
  }

  // ---- 11. shader cache directory handed to the bridge -------------------
  // The bridge takes this through a weak symbol; if it hands back nothing the
  // persistent cache silently never engages and every launch re-translates.
  {
    printf("11. shader cache directory\n");
    longan::settings_load(root);
    const std::string cache_dir = longan::trt_settings_shader_cache_dir();
    CHECK(!cache_dir.empty(), "cache directory is reported to the bridge");
    CHECK(cache_dir.find(root) == 0, "cache directory lives under LocalState");
    CHECK(cache_dir.find("shaders") != std::string::npos,
          "cache directory is the shader cache");
    CHECK(cache_dir.find("settings.ini") == std::string::npos,
          "cache directory is a directory, not the settings file");
  }

  // ---- 12. texture quality policy ---------------------------------------
  // texture_quality had no consumer; the D3D12 sampler record is where it now
  // acts, so the mapping must be monotonic, bounded, and a no-op by default.
  {
    printf("12. texture quality policy\n");
    CHECK(trt_quality_aniso_cap(0) == 1, "low tier caps anisotropy at 1");
    CHECK(trt_quality_aniso_cap(1) == 4, "medium tier caps anisotropy at 4");
    CHECK(trt_quality_aniso_cap(2) == 16, "high (default) allows the hardware max");
    CHECK(trt_quality_aniso_cap(3) == 16, "ultra is the hardware max");
    CHECK(trt_quality_aniso_cap(9) == 16, "out-of-range tier behaves as default");
    CHECK(trt_quality_clamp_aniso(2, 16) == 16, "default leaves 16x alone");
    CHECK(trt_quality_clamp_aniso(1, 16) == 4, "medium lowers 16x to 4x");
    CHECK(trt_quality_clamp_aniso(0, 8) == 1, "low lowers 8x to 1x");
    CHECK(trt_quality_clamp_aniso(3, 2) == 2, "a tier never raises the guest request");
    CHECK(trt_quality_clamp_aniso(2, 0) == 1, "zero anisotropy becomes 1");
    CHECK(trt_quality_clamp_aniso(2, 99) == 16, "invalid anisotropy falls back to the cap");
    CHECK(trt_quality_aniso_clamped(1, 16), "a real clamp is reported");
    CHECK(!trt_quality_aniso_clamped(2, 16), "the default tier reports no clamp");
    // resolution_scale vs TFX: the two scalers must never stack.
    CHECK(trt_effective_resolution_scale(75, false) == 75,
          "scale applies when TFX is off");
    CHECK(trt_effective_resolution_scale(75, true) == 100,
          "TFX on suppresses resolution_scale (no double-scale)");
    CHECK(trt_effective_resolution_scale(150, true) == 100,
          "TFX on also suppresses supersampling scale");
    CHECK(trt_effective_resolution_scale(10, false) == 50,
          "scale clamps to the 50 floor");
    CHECK(trt_effective_resolution_scale(400, false) == 200,
          "scale clamps to the 200 ceiling");
    CHECK(trt_resolution_scale_suppressed(75, true),
          "a suppressed scale is reported for the log line");
    CHECK(!trt_resolution_scale_suppressed(100, true),
          "native scale under TFX is not a suppression");
    CHECK(!trt_resolution_scale_suppressed(75, false),
          "scale without TFX is not a suppression");
    longan::settings_load(root);
    CHECK(longan::trt_settings_texture_quality_int() == 2,
          "bridge getter reports the live quality tier");
    longan::host_settings sq = longan::settings_get();
    sq.texture_quality = 0;
    longan::settings_store(sq, root);
    CHECK(longan::trt_settings_texture_quality_int() == 0,
          "changing the tier reaches the bridge getter");
    sq.texture_quality = 2;
    longan::settings_store(sq, root);
  }

  // ---- 13. built-in title preset database & profile layering ------------
  {
    printf("13. built-in title preset database & profile layering\n");
    // Verify title preset resolution
    std::string hl2_ini = longan::settings_title_preset_ini(220, "Half-Life 2");
    CHECK(hl2_ini.find("default_input=pad2kbm") != std::string::npos, "HL2 preset sets pad2kbm");
    CHECK(hl2_ini.find("launch_args=\"-game hl2 -condebug -novid\"") != std::string::npos, "HL2 preset sets launch_args");

    std::string fac_ini = longan::settings_title_preset_ini(427520, "Factorio");
    CHECK(fac_ini.find("frame_rate_cap=60") != std::string::npos, "Factorio preset sets 60 fps cap");
    CHECK(fac_ini.find("default_input=controller") != std::string::npos, "Factorio preset sets controller");

    std::string got_ini = longan::settings_title_preset_ini(2215430, "Ghost of Tsushima");
    CHECK(got_ini.find("launch_args=\"-nolauncher\"") != std::string::npos, "Ghost of Tsushima preset sets -nolauncher");
    CHECK(got_ini.find("texture_quality=2") != std::string::npos, "Ghost of Tsushima preset sets texture_quality=2");

    std::string gmod_ini = longan::settings_title_preset_ini(4000, "Garry's Mod");
    CHECK(gmod_ini.find("launch_args=\"-condebug --single-process --no-sandbox\"") != std::string::npos, "Garry's Mod preset sets args");

    std::string sfpa_ini = longan::settings_title_preset_ini(668210, "Super Fancy Pants Adventure");
    CHECK(sfpa_ini.find("default_input=controller") != std::string::npos, "SFPA preset sets controller");

    // GameMaker 1.4/2 runner family: shared boot-safe defaults.
    for (const auto& gm : {std::pair<uint32_t, const char*>{391540, "Undertale"},
                           {1671210, "Deltarune"},
                           {2231450, "Pizza Tower"},
                           {460950, "Katana ZERO"},
                           {1147860, "UFO 50"}}) {
      const std::string gm_ini = longan::settings_title_preset_ini(gm.first, gm.second);
      CHECK(gm_ini.find("default_input=pad2kbm") != std::string::npos &&
                gm_ini.find("frame_rate_cap=60") != std::string::npos &&
                gm_ini.find("resolution_scale=100") != std::string::npos,
            "GameMaker title preset sets pad2kbm, 60 fps and native scale");
    }
    CHECK(longan::settings_title_preset_ini(0, "To the Moon").empty(),
          "an unrelated title keeps no GameMaker preset");

    // Test automatic profile layering for a title directory
    std::string title_dir = root + "/FactorioGame";
#ifdef _WIN32
    CreateDirectoryA(title_dir.c_str(), nullptr);
#else
    mkdir(title_dir.c_str(), 0777);
#endif
    longan::settings_load_profile(title_dir, "");
    longan::host_settings s_fac = longan::settings_get();
    CHECK(s_fac.frame_rate_cap == 60, "Factorio automatic preset applies frame_rate_cap=60");
    CHECK(s_fac.default_input == "controller", "Factorio automatic preset applies default_input=controller");

    // Test user profile overriding title preset
    std::string user_prof_ini = "frame_rate_cap=120\n";
    longan::settings_write_user_profile(title_dir, user_prof_ini);
    longan::settings_load_profile(title_dir, "");
    longan::host_settings s_user = longan::settings_get();
    CHECK(s_user.frame_rate_cap == 120, "User profile cleanly overrides title preset frame_rate_cap");
    CHECK(s_user.default_input == "controller", "User profile inherits unoverridden preset default_input");

    // Test starter profile generation writing out preset
    std::string starter_dir = root + "/HalfLife2Profile";
    CHECK(longan::settings_write_profile_stub(starter_dir, "Half-Life 2") == 1, "starter profile written");
    std::string starter_text = longan::settings_read_user_profile(starter_dir);
    CHECK(starter_text.find("launch_args=\"-game hl2 -condebug -novid\"") != std::string::npos,
          "starter profile includes verified title preset");

    // Test JSON title override (title.json)
    std::string json_title_dir = root + "/JsonTestGame";
#ifdef _WIN32
    CreateDirectoryA(json_title_dir.c_str(), nullptr);
#else
    mkdir(json_title_dir.c_str(), 0777);
#endif
    {
      FILE* fj = fopen((json_title_dir + "/title.json").c_str(), "wb");
      fputs("{\n  \"args\": \"-skipintro -dx11\",\n  \"resolution_scale\": 85,\n  \"vsync\": false\n}\n", fj);
      fclose(fj);
    }
    longan::settings_load_profile(json_title_dir, "");
    longan::host_settings s_json = longan::settings_get();
    CHECK(s_json.launch_args == "-skipintro -dx11", "title.json overrides launch_args (via args alias)");
    CHECK(s_json.resolution_scale == 85, "title.json overrides resolution_scale");
    CHECK(s_json.vsync == false, "title.json overrides vsync boolean");
    longan::settings_clear_profile();

    // Test mod support in JSON and INI
    std::string mod_test_dir = root + "/ModTestGame";
#ifdef _WIN32
    CreateDirectoryA(mod_test_dir.c_str(), nullptr);
#else
    mkdir(mod_test_dir.c_str(), 0777);
#endif
    {
      FILE* fm = fopen((mod_test_dir + "/title.json").c_str(), "wb");
      fputs("{\n  \"mod\": \"chaos_mode\",\n  \"mod_path\": \"/mods/chaos\"\n}\n", fm);
      fclose(fm);
    }
    longan::settings_load_profile(mod_test_dir, "");
    longan::host_settings s_mod = longan::settings_get();
    CHECK(s_mod.mod_profile == "chaos_mode", "title.json sets mod_profile via mod alias");
    CHECK(s_mod.mod_path == "/mods/chaos", "title.json sets mod_path");
    CHECK(longan::trt_settings_mod_profile() == "chaos_mode", "trt_settings_mod_profile returns chaos_mode");
    CHECK(longan::trt_settings_mod_path() == "/mods/chaos", "trt_settings_mod_path returns /mods/chaos");
    CHECK(longan::trt_settings_mods_enabled() == true, "trt_settings_mods_enabled default true");
    longan::settings_clear_profile();

    // Cleanup title_dir
    longan::settings_clear_profile();
  }

  // ---- 14. TFX upscaling settings, layering, and validation --------------
  {
    printf("14. TFX upscaling settings\n");
    longan::host_settings def{};
    CHECK(!def.tfx_upscale && def.tfx_mode == "auto" &&
              def.tfx_internal_width == 1280 && def.tfx_internal_height == 720 &&
              def.tfx_sharpness == 80,
          "TFX defaults are off / auto / 1280x720 / sharpness 80");

    longan::host_settings ds{};
    CHECK(longan::apply_dashboard_settings(
              R"({"tfx_upscale":true,"tfx_mode":"fsr1","tfx_internal_width":1600,"tfx_internal_height":900,"tfx_sharpness":65})",
              ds) &&
              ds.tfx_upscale && ds.tfx_mode == "fsr1" &&
              ds.tfx_internal_width == 1600 && ds.tfx_internal_height == 900 &&
              ds.tfx_sharpness == 65,
          "dashboard JSON applies TFX settings");
    const std::string json_out = longan::dashboard_settings_json(ds);
    CHECK(json_out.find("\"tfx_upscale\":true") != std::string::npos &&
              json_out.find("\"tfx_mode\":\"fsr1\"") != std::string::npos &&
              json_out.find("\"tfx_sharpness\":65") != std::string::npos,
          "dashboard JSON serializes TFX settings");

    longan::host_settings clamped{};
    clamped.apply_ini("tfx_upscale=1\ntfx_mode=invalid_mode\ntfx_internal_width=100\n"
                      "tfx_internal_height=5000\ntfx_sharpness=250\n");
    CHECK(clamped.tfx_upscale && clamped.tfx_mode == "auto" &&
              clamped.tfx_internal_width == 320 && clamped.tfx_internal_height == 2160 &&
              clamped.tfx_sharpness == 100,
          "INI rejects unknown tfx_mode and clamps dimensions/sharpness");

    longan::settings_load(root);
    longan::settings_set_game_needs_tfx(true, "integer", 960, 540);
    CHECK(longan::trt_settings_tfx_upscale_int() == 1 &&
              longan::trt_settings_tfx_mode_int() == 2 &&
              longan::trt_settings_tfx_internal_width_int() == 960 &&
              longan::trt_settings_tfx_internal_height_int() == 540 &&
              !longan::settings_get_global().tfx_upscale,
          "game-needs TFX defaults apply to live launch without mutating global defaults");

    std::string tfx_dir = root + "/TfxLayerGame";
#ifdef _WIN32
    CreateDirectoryA(tfx_dir.c_str(), nullptr);
#else
    mkdir(tfx_dir.c_str(), 0777);
#endif
    longan::settings_write_user_profile(
        tfx_dir, "tfx_mode=rcas\ntfx_internal_width=0\ntfx_internal_height=0\ntfx_sharpness=95\n");
    longan::settings_load_profile("", tfx_dir);
    CHECK(longan::trt_settings_tfx_upscale_int() == 1 &&
              longan::trt_settings_tfx_mode_int() == 3 &&
              longan::trt_settings_tfx_internal_width_int() == 0 &&
              longan::trt_settings_tfx_internal_height_int() == 0 &&
              longan::trt_settings_tfx_sharpness_int() == 95,
          "user profile overrides game-needs TFX defaults while inheriting tfx_upscale");
    longan::settings_clear_profile();
    CHECK(longan::trt_settings_tfx_upscale_int() == 0 &&
              longan::trt_settings_tfx_mode_int() == 0 &&
              longan::trt_settings_tfx_internal_width_int() == 1280 &&
              longan::trt_settings_tfx_internal_height_int() == 720,
          "settings_clear_profile clears game-needs and profile TFX overrides");
  }

  // fsb_decode config & per-title profile override coverage
  {
    longan::host_settings def{};
    CHECK(!def.fsb_decode, "fsb_decode defaults to false until live console audio verification");
    CHECK(def.to_ini().find("fsb_decode=0\n") != std::string::npos,
          "to_ini() serializes fsb_decode=0 by default");

    longan::host_settings on{};
    on.apply_ini("fsb_decode=1\n");
    CHECK(on.fsb_decode && on.to_ini().find("fsb_decode=1\n") != std::string::npos,
          "apply_ini(fsb_decode=1) enables fsb_decode and round-trips");

    longan::host_settings on_true{};
    on_true.apply_ini("fsb_decode=true\n");
    CHECK(on_true.fsb_decode, "apply_ini(fsb_decode=true) enables fsb_decode");

    on_true.apply_ini("fsb_decode=0\n");
    CHECK(!on_true.fsb_decode, "apply_ini(fsb_decode=0) disables fsb_decode");

    longan::settings_load(root);
    CHECK(!longan::trt_settings_fsb_decode(),
          "live trt_settings_fsb_decode() starts false with default settings");
    std::string fsb_dir = root + "/FsbProfileGame";
#ifdef _WIN32
    CreateDirectoryA(fsb_dir.c_str(), nullptr);
#else
    mkdir(fsb_dir.c_str(), 0777);
#endif
    longan::settings_write_user_profile(fsb_dir, "fsb_decode=1\n");
    longan::settings_load_profile("", fsb_dir);
    CHECK(longan::trt_settings_fsb_decode() && !longan::settings_get_global().fsb_decode,
          "per-title profile enables live fsb_decode without mutating global default");
    longan::settings_clear_profile();
    CHECK(!longan::trt_settings_fsb_decode(),
          "settings_clear_profile() restores fsb_decode=false");
  }


  // Hardening: out-of-range integers, environment line injection, oversized INI.
  {
    longan::host_settings h{};
    h.apply_ini("mouse_speed=99999999999999999999999999\nbg_brightness=-99999999999999999999999\n"
                "frame_rate_cap=99999999999999999999\nlog_lines=12abc\n");
    CHECK(h.mouse_speed == 100, "huge positive mouse_speed saturates and clamps to 100");
    CHECK(h.bg_brightness == 50, "huge negative bg_brightness saturates and clamps to 50");
    CHECK(h.frame_rate_cap == 120, "huge frame_rate_cap clamps to 120");
    CHECK(h.log_lines == 12, "trailing junk after digits is ignored like atoi");
    longan::host_settings z{};
    z.apply_ini("mouse_speed=abc\n");
    CHECK(z.mouse_speed == 1, "non-numeric mouse_speed behaves as 0 and clamps to 1");

#ifndef _WIN32
    setenv("TIRAMISU_MOUSE_SPEED", "40\nwheel_speed=90", 1);
    longan::settings_load(root);
    longan::settings_apply_env();
    CHECK(longan::settings_get().wheel_speed != 90 &&
              longan::settings_get().mouse_speed != 40,
          "environment override with an embedded newline is ignored, not split into lines");
    unsetenv("TIRAMISU_MOUSE_SPEED");
    setenv("TIRAMISU_MOUSE_SPEED", "40", 1);
    longan::settings_load(root);
    longan::settings_apply_env();
    CHECK(longan::settings_get().mouse_speed == 40,
          "plain environment override still applies");
    unsetenv("TIRAMISU_MOUSE_SPEED");

    {
      FILE* f = fopen((root + "/settings.ini").c_str(), "wb");
      fputs("mouse_speed=77\n", f);
      std::string pad(1100 * 1024, '#');
      fwrite(pad.data(), 1, pad.size(), f);
      fclose(f);
    }
    longan::settings_load(root);
    CHECK(longan::settings_get_global().mouse_speed != 77,
          "oversized settings.ini (>1 MiB) is ignored and defaults are kept");
    {
      FILE* f = fopen((root + "/settings.ini").c_str(), "wb");
      fputs("mouse_speed=77\n", f);
      fclose(f);
    }
    longan::settings_load(root);
    CHECK(longan::settings_get_global().mouse_speed == 77,
          "normal-size settings.ini still loads");
#endif
  }

  // Controller remap keys: INI parse/clamp, profile override, dashboard
  // JSON, and the cfg the input bridge consumes.
  {
    longan::host_settings s;
    CHECK(s.pad_remap.empty() && !s.pad_swap_sticks && s.pad_deadzone == 0 &&
              s.pad_sensitivity == 100 && s.pad_trigger_threshold == 0,
          "remap defaults are identity");
    const int n = s.apply_ini(
        "pad_remap=a=b,b=a\npad_swap_sticks=1\npad_invert_ry=true\n"
        "pad_trigger_threshold=999\npad_deadzone=99\npad_sensitivity=1\n");
    CHECK(n == 6 && s.pad_remap == "a=b,b=a" && s.pad_swap_sticks &&
              s.pad_invert_ry && s.pad_trigger_threshold == 254 &&
              s.pad_deadzone == 50 && s.pad_sensitivity == 10,
          "remap keys parse and clamp");
    longan::host_settings back;
    back.apply_ini(s.to_ini());
    CHECK(back.pad_remap == "a=b,b=a" && back.pad_swap_sticks &&
              back.pad_invert_ry && back.pad_trigger_threshold == 254 &&
              back.pad_deadzone == 50 && back.pad_sensitivity == 10,
          "remap keys round-trip through to_ini");
    longan::host_settings stock;
    CHECK(stock.to_ini().find("pad_remap") == std::string::npos &&
              stock.to_ini().find("pad_deadzone") == std::string::npos &&
              stock.to_ini().find("pad_swap") == std::string::npos,
          "identity remap writes no remap keys (stock ini unchanged)");

    const std::string json = longan::dashboard_settings_json(s);
    CHECK(json.find("\"pad_remap\":\"a=b,b=a\"") != std::string::npos &&
              json.find("\"pad_swap_sticks\":true") != std::string::npos &&
              json.find("\"pad_deadzone\":50") != std::string::npos,
          "dashboard JSON exposes remap keys");
    longan::host_settings dash;
    CHECK(longan::apply_dashboard_settings(
              "{\"pad_remap\":\"x=y\",\"pad_invert_ly\":true,"
              "\"pad_sensitivity\":150}",
              dash) &&
              dash.pad_remap == "x=y" && dash.pad_invert_ly &&
              dash.pad_sensitivity == 150,
          "dashboard JSON applies remap keys");

    longan::settings_load(root);
    const std::string titles = root + "/remap-titles";
    CHECK(longan::settings_write_profile_stub(titles, "remapdemo") == 1,
          "remap profile stub written");
    CHECK(read_file(titles + "/tiramisu.profile.ini")
                  .find("# pad_remap=") != std::string::npos,
          "profile stub documents the remap keys");
    {
      FILE* f = fopen((titles + "/tiramisu.profile.ini").c_str(), "wb");
      fputs("pad_remap=a=b,b=a\npad_invert_ry=1\npad_deadzone=20\n", f);
      fclose(f);
    }
    longan::settings_load_profile("", titles);
    const trt_pad_remap_cfg cfg = longan::trt_settings_pad_remap();
    CHECK(cfg.button_map[12] == 0x2000 && cfg.button_map[13] == 0x1000 &&
              cfg.invert_ry && cfg.deadzone_pct == 20 &&
              cfg.sensitivity_pct == 100,
          "per-title profile builds the remap cfg");
    longan::settings_clear_profile();
    CHECK(trt_pad_remap_is_identity(longan::trt_settings_pad_remap()),
          "clearing the profile restores identity remap");
  }

#ifdef _WIN32
  RemoveDirectoryA(root.c_str());
#else
  (void)system(("rm -rf " + root).c_str());
#endif

  printf("  result: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
