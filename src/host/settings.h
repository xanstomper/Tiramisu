// tiramisu/src/host/settings.h
// Tiramisu host settings: persisted to LocalState\settings.ini as plain
// `key=value` text. The guest-facing knobs (reported OS version, GC
// write-watch override) are consumed by the trt bridge layer via the
// trt_settings_* getters — a game that checks the OS version or gates its
// allocator on a registry surface gets what the user set, not a constant.
//
// Pure std::string/file I/O: offline-gateable on Linux, no WinRT.
#ifndef TIRAMISU_SETTINGS_H
#define TIRAMISU_SETTINGS_H

#include <cstdint>
#include <string>
#include <string_view>

#include "../trt/pad_remap.h"  // trt_pad_remap_cfg

namespace longan {

struct host_settings {
  // ---- game defaults ----
  std::string default_input = "auto";  // auto | controller | kbm | pad2kbm
  std::string auto_launch;             // game name to auto-launch after startup, e.g. "Sekiro"
  // Per-title launch arguments (also settable in a per-title profile file).
  // A game-shipped tiramisu_args.txt still wins over both.
  std::string launch_args;
  // Comma-separated host services a title expects ("xinput,wasapi,steam").
  // A title that needs one we do not have should say so in the log before it
  // fails somewhere confusing; a typo in the list is caught the same way.
  std::string required_services;
  // Optional UNC or mounted-directory root for game folders streamed from a
  // PC share; scanned alongside LocalState and packaged network-games.
  std::string network_games_root;
  // Dev Mode D: drive (issue #21): store new games on the Xbox Dev Mode
  // D: (Developer Scratch) partition when it is available, instead of
  // the small LocalState (U:) pool. Off: keep installing into
  // LocalState\games. Read at boot after settings.ini loads.
  bool dev_drive_games = true;
  int mouse_speed = 50;                // gamepad-as-mouse speed, 1..100
  int wheel_speed = 50;                // pad dpad wheel speed, 1..100
  bool pad_vibration = true;           // let guests rumble the pad

  // ---- per-title controller remap (identity defaults; see pad_remap.h) ----
  // Set globally here or per title in tiramisu.profile.ini / title.json.
  // Guest-facing only: dashboard nav and pad-as-mouse are not remapped.
  std::string pad_remap;               // button map, e.g. "a=b,b=a,lb=none"
  bool pad_swap_sticks = false;        // left stick <-> right stick
  bool pad_swap_triggers = false;      // LT <-> RT
  bool pad_invert_lx = false;
  bool pad_invert_ly = false;
  bool pad_invert_rx = false;
  bool pad_invert_ry = false;
  int pad_trigger_threshold = 0;       // 0=off, 1..254 (rescaled above)
  int pad_deadzone = 0;                // raw-axis deadzone %, 0=off, 0..50
  int pad_sensitivity = 100;           // raw-axis sensitivity %, 10..200

  // ---- OS personality reported to guests (games gate on this) ----
  int os_major = 10;
  int os_minor = 0;
  int os_build = 19045;                // Win10 22H2
  bool win11_personality = false;      // 10.0.22000+ (some engines require)

  // ---- compatibility surfaces ----
  bool write_watch = true;             // GetWriteWatch honest impl (GC)
  bool steam_auth = true;              // allow Steam QR link (own account)
  bool fsb_decode = false;             // let FMOD Studio decode FSB5 on console
                                       // (off: heap corruption history, Series S)
  bool crash_report = false;            // opt-in crash reporting (default off)
  bool check_for_updates = true;        // check GitHub for a newer release at startup
  std::string update_seen_version;      // newest release version already notified about
  std::string update_feed_url =
      "https://api.github.com/repos/xanstomper/Tiramisu/releases/latest";
  std::string needs_feed_url =
      "https://raw.githubusercontent.com/xanstomper/Tiramisu/master/data/game-needs-feed.json";
  bool telemetry_prompt_done = false;   // first-run welcome opt-in prompt shown
  bool show_qr = true;                 // QR overlay on the TV dashboard
  int log_lines = 14;                  // dashboard log tail lines, 4..40

  // ---- on-screen overlay (new) ----
  bool show_fps = true;                // FPS counter overlay in-game
  bool show_sysinfo = false;           // CPU/GPU/RAM overlay
  bool quick_menu_enabled = true;      // Shift+Tab opens quick menu

  // ---- performance & tuning ----
  int resolution_scale = 100;          // render resolution %, 50..200; ignored while tfx_upscale is on (no double-scale)
  int frame_rate_cap = 60;             // 0=unlimited, 30, 60, 120
  int memory_budget_mb = 4096;         // guest heap cap, 1024..8192
  int deferred_vmem_threshold_mb = 16; // deferred virtual commit threshold, 1..512
  bool vsync = true;                   // present with VSync
  bool shader_cache = true;             // cache SPIR-V->HLSL translations and HLSL->DXBC bytecode on disk
  int audio_buffer_ms = 20;            // WASAPI buffer, 10..50
  int input_deadzone = 15;             // gamepad deadzone %, 0..50
  int texture_quality = 2;             // 0=low, 1=med, 2=high, 3=ultra; caps guest anisotropy (1/4/16/16), never raises it

  // ---- TFX (Tiramisu Flux) spatial upscaling (off by default) ----
  bool tfx_upscale = false;            // FSR 1 / integer / RCAS per-game toggle
  std::string tfx_mode = "auto";       // auto | fsr1 | integer | rcas
  int tfx_internal_width = 1280;       // internal render width (0=native, 1280=720p)
  int tfx_internal_height = 720;       // internal render height (0=native, 720=720p)
  int tfx_sharpness = 80;              // RCAS sharpness 0..100 (80 = 0.2 stops)
  bool tfx_disable_depth = false;      // Phase 2 Dispatch A: force flow-only disocclusion
  bool tfx_disable_hud = false;        // Phase 2 Dispatch A: disable HUD compositing
  bool tfx_disable_camera = false;     // Phase 2 Dispatch B: disable global camera compensation
  std::string tfx_frame_gen = "off";   // Phase 3: off (default) | auto (profile+adaptive) | on (force on)

  // ---- live streaming (issue #16, slice 1 video + slice 2 audio) ----
  // Off by default: the Present path does one atomic flag check until the
  // player turns this on. Audio is captured from the host mixer (slice 2)
  // and encoded as AAC into the same fMP4 stream.
  bool record_enabled = false;         // serve /api/stream from the game
  bool record_audio = true;            // include the AAC audio track
  int record_bitrate_bps = 12000000;   // 12 Mbps, clamped 1..50 Mbps
  int record_width = 0;                // 0 = native, clamped 320..3840
  int record_height = 0;               // 0 = native, clamped 180..2160
  int record_fps = 0;                  // 0 = present rate, else clamped 15..60

  // ---- mod support ----
  std::string mod_profile;             // active mod profile name (e.g. "default")
  std::string mod_path;                // optional explicit host path for mods
  bool mods_enabled = true;            // master toggle for mod overlays

  // ---- theme & background ----
  int theme_preset = 0;                // Index into the theme table
  int bg_style = 0;                    // 0=Waves, 1=Gradient, 2=Solid, 3=Aurora, 4=Starfield, 5=Particles, 6=Plasma, 7=Neon Grid, 8=Custom wallpaper
  int bg_brightness = 100;             // 50..100 percent
  bool art_drift = true;
  bool art_accent = true;
  bool idle_gallery = true;
  bool nav_haptics = false;
  int art_dim = 0;
  int sound_pack = 0;
  int menu_volume = 100;
  int idle_seconds = 15;
  bool clock_24h = false;
  bool quick_intro = true;
  int title_background = 2;            // 0=theme only, 1=short banner, 2=full screen
  bool bg_motion = true;               // animate background shader
  bool startup_animation = false;     // enter the dashboard directly by default

  std::string to_ini() const;
  // Apply parsed ini on top of the current values (missing keys keep
  // defaults). Returns the number of keys applied (0 for an empty file).
  int apply_ini(const std::string& text);
};

inline constexpr int christmas_theme = 9;
inline constexpr int halloween_theme = 10, midnight_theme = 11, aurora_theme = 12;
inline constexpr int custom_wallpaper = 8;
struct trt_theme_def {
  const char* name;
  float accent[3];
  float accent2[3];
  float champ_hi[3];
  float champ_lo[3];
  float glass[3];
  float glass2[3];
  float tint[3];
};
const trt_theme_def& trt_theme_at(int preset);  // clamps to range
int trt_theme_count();

// Load from <local_state>\settings.ini (missing file = defaults) and store
// as the live settings. Returns the applied-key count.
int settings_load(const std::string& local_state);
std::string settings_local_state();
// Apply TIRAMISU_<KEY> environment overrides on top of whatever is loaded
// (for a launcher that needs one knob changed for a single run). Returns the
// number of overrides applied. Values go through the same validation as the
// ini, so a bad env value clamps instead of poisoning the session.
int settings_apply_env();
// Returns verified title-specific profile INI text for known titles
// by Steam AppID or title name, or empty string if none.
std::string settings_title_preset_ini(uint32_t app_id, const std::string& title_name);

// Apply the game's profile, then its writable override, over global
// settings. Environment overrides have final precedence. Returns the
// number of profile and environment keys applied.
int settings_load_profile(const std::string& game_dir,
                          const std::string& user_profile_dir = "");
// Read user JSON profile overrides (title.json or tiramisu.title.json).
std::string settings_read_user_json_profile(const std::string& dir);
// Write a commented starter profile to <dir>/tiramisu.profile.ini, creating
// <dir> if needed. An existing file is never touched. Returns 1 when written,
// 0 when one was already there, -1 on I/O failure.
int settings_write_profile_stub(const std::string& dir,
                                const std::string& title);
// Which ids in a comma-separated required_services list this host does not
// recognise. Returns the count and fills unknown with them (empty when all
// are known). Pure: used by the host log line and by the offline tests.
int settings_unknown_services(const std::string& list,
                              std::string* unknown = nullptr);
// Flat JSON settings exchanged by the transfer dashboard.
std::string dashboard_settings_json(const host_settings& settings);
bool apply_dashboard_settings(std::string_view input, host_settings& settings);

// Persist global defaults and recompute the effective launch settings.
bool settings_store(const host_settings& s, const std::string& local_state);
// Sink for settings-side failures: a hotkey change that could not be written
// back to settings.ini. The host registers longan::log_line here at boot;
// the offline tests link settings.cpp without a logger and leave it null,
// which drops the message instead of dragging the logger into the link. A
// save error must never block input or throw.
void settings_set_log_sink(void (*sink)(const char*));
host_settings settings_get_global();
void settings_clear_profile();
// Safe mode for one launch (crash-loop guard, launch_guard.h): while set,
// the live settings are the global defaults with TFX/frame-gen off, mods
// off, default input and native resolution — per-title profile and needs
// overrides are skipped entirely. settings_clear_profile() ends it, so it
// can never leak into the dashboard or the next title. Nothing is persisted.
void settings_set_safe_mode(bool on);
bool settings_safe_mode();
// Apply per-game TFX defaults mined from data/game-needs.json underneath user
// profile overrides (tiramisu.profile.ini / title.json).
void settings_set_game_needs_tfx(bool upscale, const std::string& mode,
                                 int internal_width, int internal_height,
                                 bool fg_enabled = false,
                                 const std::string& fg_depth = "flow-only",
                                 const std::string& fg_reason = "");
// Per-game dashboard settings read/write (live when the title is active).
host_settings settings_get_for_game(const std::string& game_dir,
                                    const std::string& user_profile_dir);
bool settings_apply_game_dashboard(std::string_view input,
                                   const std::string& game_dir,
                                   const std::string& user_profile_dir);
void settings_reload_if_active_profile(const std::string& game_dir,
                                       const std::string& user_profile_dir);
std::string settings_title_profile_dir(const std::string& local_state,
                                      const std::string& source_path);
std::string settings_read_user_profile(const std::string& profile_dir);
bool settings_write_user_profile(const std::string& profile_dir, const std::string& text);
host_settings settings_get();

// ---- consumed by the trt bridge layer ----
// OS version the guest sees (GetVersionExW / GetVersionExW bridge reads it).
void trt_settings_os(int* major, int* minor, int* build);
// Whether the write-watch bridge answers with the real implementation
// (true) or forces the honest fail (false; user disabled GWW).
bool trt_settings_write_watch();
// Whether guest pad-rumble requests reach the pad (false = swallow).
bool trt_settings_pad_vibration();

// ---- overlay getters (new) ----
bool trt_settings_show_fps();
bool trt_settings_show_sysinfo();
bool trt_settings_quick_menu_enabled();

// ---- performance/tuning getters (new) ----
int trt_settings_resolution_scale();   // render resolution %, 50..200
int trt_settings_frame_rate_cap();     // 0=unlimited, 30, 60, 120
int trt_settings_memory_budget_mb();   // guest heap cap MB
bool trt_settings_vsync();
bool trt_settings_fsb_decode();
bool trt_settings_crash_report();
bool trt_settings_shader_cache();
int trt_settings_audio_buffer_ms();
int trt_settings_input_deadzone();
// Active title's controller remap profile, built from the pad_* keys
// above (per-title profile values win via settings_load_profile).
trt_pad_remap_cfg trt_settings_pad_remap();
// C-linkage form the trt input layer takes as a weak symbol. Returns 1
// and fills *out, or 0 when out is null.
extern "C" int trt_settings_pad_remap_cfg(trt_pad_remap_cfg* out);
int trt_settings_texture_quality();
int trt_settings_deferred_vmem_threshold_mb();
std::string trt_settings_mod_profile();
std::string trt_settings_mod_path();
bool trt_settings_mods_enabled();
int trt_settings_theme_preset();
int trt_settings_bg_style();
int trt_settings_bg_brightness();
bool trt_settings_bg_motion();
struct dashboard_preferences {
  bool drift, accent, gallery, haptics;
  int dim, sounds;
  int preset, background, brightness, titles;
  bool animate;
  int menu_volume=100, idle_seconds=15;
  bool clock_24h=false, show_qr=true;
};
dashboard_preferences dashboard_preferences_get();
int trt_settings_title_background();
// Directory for the persistent SPIR-V->HLSL cache (<LocalState>\cache\shaders).
// C linkage so the bridge can take it as a weak symbol.
extern "C" const char* trt_settings_shader_cache_dir();
// Texture quality tier (0=low .. 3=ultra) for the D3D12 sampler policy. C
// linkage for the same weak-symbol reason as the cache directory above.
extern "C" int trt_settings_texture_quality_int();
// TFX (Tiramisu Flux) upscaling settings. C linkage so bridge_d3d can resolve
// them weakly without breaking standalone offline tests that omit settings.cpp.
bool trt_settings_tfx_upscale();
std::string trt_settings_tfx_mode();
std::string trt_settings_tfx_frame_gen();
int trt_settings_tfx_internal_width();
int trt_settings_tfx_internal_height();
int trt_settings_tfx_sharpness();
extern "C" int trt_settings_tfx_upscale_int();
extern "C" int trt_settings_tfx_mode_int();
extern "C" int trt_settings_tfx_internal_width_int();
extern "C" int trt_settings_tfx_internal_height_int();
extern "C" int trt_settings_tfx_sharpness_int();
extern "C" int trt_settings_tfx_disable_depth_int();
extern "C" int trt_settings_tfx_disable_hud_int();
extern "C" int trt_settings_tfx_disable_camera_int();
extern "C" int trt_settings_tfx_frame_gen_int();
extern "C" int trt_settings_tfx_profile_fg_int();
extern "C" int trt_settings_tfx_profile_depth_int();
extern "C" const char* trt_settings_tfx_profile_reason_str();

// ---- TFX hotkeys (F6 / Shift+F6 / F7) ----
// Flip the global upscaling toggle in the live and the persisted settings
// and write settings.ini. Returns the new value. A failed write is reported
// through settings_set_log_sink and the live value stays flipped, so a full
// disk costs the player a re-press, never the toggle they just made.
bool trt_settings_toggle_tfx_upscale();
// Advance auto -> fsr1 -> integer -> rcas -> auto in the live and the
// persisted settings, write settings.ini, and return the new mode. A mode
// outside that list is rejected back to auto rather than guessed forward.
std::string trt_settings_cycle_tfx_mode();
// Advance off -> auto -> on -> off in the live and the persisted settings,
// write settings.ini, and return the new value.
std::string trt_settings_cycle_tfx_frame_gen();

} // namespace longan

#endif
