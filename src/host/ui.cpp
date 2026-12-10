// tiramisu/src/host/ui.cpp
// Native Direct2D / DirectWrite implementation of the Tiramisu Xbox Series X|S
// Tiramisu dashboard, controllers, settings, and in-game overlays.
#include "ui.h"
#include "dashboard_dissolve.h"
#include "dashboard_motion_editor.h"
#include "dashboard_text.h"
#include "console_detect.h"
#include "host_log.h"
#include <d2d1effects.h>
#include <winrt/base.h>
#include "cursor_art.h"
#include "boot_anim.h"
#include "cover_art.h"
#include "launch_failure.h"
#include "launch_stage.h"
#include "launch_verdict.h"
#include "settings.h"
#include "steam_client.h"
#include "telemetry.h"
#include "webxfer.h"
#include "tiramisu_mascot.h"
#include "ui_sfx.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <d2d1_1.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <windows.h>

#include "vendor/qrcodegen.h"

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")

namespace longan {

namespace {

float g_w = 1920.0f, g_h = 1080.0f;
ID2D1Factory1* g_factory = nullptr;
ID2D1PathGeometry* g_cursor_shape = nullptr;
ID2D1DeviceContext* g_ctx = nullptr;
ID2D1Device* g_d2d_device = nullptr;
IDXGISwapChain1* g_swap = nullptr;
IDWriteFactory* g_dw = nullptr;
dashboard_text_cache g_dashboard_text;
thread_local bool t_host_draw = false;
bool g_last_gen_ui = false;
winrt::com_ptr<ID2D1PathGeometry> g_wifi_arcs;
winrt::com_ptr<ID2D1LinearGradientBrush> g_specular_rim, g_cover_scrim, g_ambient_scrim;
// Launch loader: full-bleed art scrims, the title wash, and the two bar fill
// gradients (accent when launching, red when it stopped).
winrt::com_ptr<ID2D1LinearGradientBrush> g_loader_scrim_lr, g_loader_scrim_bt,
    g_loader_scrim_top, g_loader_wash, g_loader_fill, g_loader_fill_danger,
    g_loader_shimmer;

// Brushes
ID2D1SolidColorBrush* g_br_white = nullptr;     // #FFFFFF crisp pure white
ID2D1SolidColorBrush* g_br_accent = nullptr;    // #DFCFC9 luminous champagne-pearl
ID2D1SolidColorBrush* g_br_accent2 = nullptr;   // #C9B5AE warm champagne
ID2D1SolidColorBrush* g_br_ink = nullptr;       // #141318 dark pill ink
ID2D1SolidColorBrush* g_br_sub = nullptr;       // #E4E1E6 bright secondary text
ID2D1SolidColorBrush* g_br_dim = nullptr;       // #ACA8B2 cool muted text
ID2D1SolidColorBrush* g_br_glass = nullptr;     // rgba(28,30,38,0.84)
ID2D1SolidColorBrush* g_br_glass2 = nullptr;    // rgba(42,45,56,0.90)
ID2D1SolidColorBrush* g_br_border = nullptr;    // rgba(255,255,255,0.16)
ID2D1SolidColorBrush* g_br_border_hi = nullptr; // rgba(255,255,255,0.38)
ID2D1SolidColorBrush* g_br_pill_bg = nullptr;   // rgba(255,255,255,0.10)
ID2D1SolidColorBrush* g_br_shadow = nullptr;    // rgba(0,0,0,0.62) text shadow
ID2D1SolidColorBrush* g_br_scrim = nullptr;     // rgba(8,9,13,0.58) hero scrim
ID2D1SolidColorBrush* g_br_scrim_deep = nullptr; // rgba(8,9,13,0.82) deep bottom scrim
ID2D1SolidColorBrush* g_br_xbox_a = nullptr;    // #35C759
ID2D1SolidColorBrush* g_br_xbox_b = nullptr;    // #E5484D
ID2D1SolidColorBrush* g_br_xbox_x = nullptr;    // #2B8AFF
ID2D1SolidColorBrush* g_br_xbox_y = nullptr;    // #F5B700

// Steam's Room hardcoded palette (ignores dashboard color theme)
ID2D1SolidColorBrush* g_br_stm_panel = nullptr;     // rgba(23,32,46,0.92)
ID2D1SolidColorBrush* g_br_stm_panel_hi = nullptr;  // rgba(32,45,64,0.96)
ID2D1SolidColorBrush* g_br_stm_border = nullptr;    // rgba(102,192,244,0.25)
ID2D1SolidColorBrush* g_br_stm_blue = nullptr;      // #1a9fff
ID2D1SolidColorBrush* g_br_stm_blue_hi = nullptr;   // #66c0f4
ID2D1SolidColorBrush* g_br_stm_blue_dim = nullptr;  // rgba(26,159,255,0.18)
ID2D1SolidColorBrush* g_br_stm_green_bg = nullptr;  // #4c6b22
ID2D1SolidColorBrush* g_br_stm_green_txt = nullptr; // #a4d007
ID2D1SolidColorBrush* g_br_stm_online = nullptr;    // #4cd964
ID2D1SolidColorBrush* g_br_stm_gray = nullptr;      // #8f98a0
ID2D1SolidColorBrush* g_br_stm_white = nullptr;     // #ffffff
ID2D1SolidColorBrush* g_br_stm_scrim = nullptr;     // rgba(10,16,23,0.76)
ID2D1SolidColorBrush* g_br_stm_track = nullptr;     // rgba(15,23,34,0.85)
ID2D1SolidColorBrush* g_br_stm_danger = nullptr;    // #d94a4a

// Live theme state (updated by ui_apply_theme_if_dirty)
int g_applied_theme = -1;
int g_applied_bg_style = -1;
int g_applied_bg_brightness = -1;
void ui_apply_theme_if_dirty() {
  const int preset = motion::theme_index(trt_settings_theme_preset());
  const int style = trt_settings_bg_style();
  const int bright = trt_settings_bg_brightness();
  if (preset == g_applied_theme && style == g_applied_bg_style &&
      bright == g_applied_bg_brightness) {
    return;
  }
  const trt_theme_def& th = trt_theme_at(preset);
  if (g_br_accent) {
    g_br_accent->SetColor(D2D1::ColorF(th.accent[0], th.accent[1], th.accent[2], 1.0f));
  }
  if (g_br_accent2) {
    g_br_accent2->SetColor(D2D1::ColorF(th.accent2[0], th.accent2[1], th.accent2[2], 1.0f));
  }
  if (g_br_glass) {
    g_br_glass->SetColor(D2D1::ColorF(th.glass[0], th.glass[1], th.glass[2], 0.97f));
  }
  if (g_br_glass2) {
    g_br_glass2->SetColor(D2D1::ColorF(th.glass2[0], th.glass2[1], th.glass2[2], 1.0f));
  }
  g_applied_theme = preset;
  g_applied_bg_style = style;
  g_applied_bg_brightness = bright;
}

// Typography
IDWriteTextFormat* g_f_hero = nullptr;    // 50pt Bold
IDWriteTextFormat* g_f_hero_md = nullptr; // 36pt Bold (auto-fit long hero titles)
IDWriteTextFormat* g_f_stat = nullptr;    // 44pt Bold
IDWriteTextFormat* g_f_h2 = nullptr;      // 24pt SemiBold
IDWriteTextFormat* g_f_nav = nullptr;     // 18pt SemiBold
IDWriteTextFormat* g_f_body = nullptr;    // 16.5pt Normal
IDWriteTextFormat* g_f_small = nullptr;   // 14pt Normal
IDWriteTextFormat* g_f_mono = nullptr;    // 13.5pt Consolas
IDWriteTextFormat* g_f_btn = nullptr;     // 12.5pt Bold centered

// The top-right logo and game artwork use device-owned bitmaps.
ID2D1Bitmap* g_logo_bmp = nullptr;
winrt::com_ptr<ID2D1Bitmap> g_dissolve_atlas;
struct gpu_cover {
  ID2D1Bitmap* bmp = nullptr;
  uint64_t version = 0;
  unsigned w = 0;
  unsigned h = 0;
};
std::unordered_map<std::string, gpu_cover> g_cover_bmps;
std::unordered_map<std::string, gpu_cover> g_hero_bmps;
std::unordered_map<std::string, gpu_cover> g_portrait_bmps;
ID2D1Bitmap* g_boot_bmp = nullptr;
std::vector<uint8_t> g_boot_upload;
uint64_t g_boot_frame_ver = 0;

// Dashboard state
std::vector<std::wstring> g_setup_steps;
int g_setup_done_count = 0;
bool g_setup_finished = false;
bool g_first_run = false;  // land straight on Home once booted!
std::wstring g_transfer_url;
std::wstring g_transfer_status;
std::wstring g_control_hint;
std::vector<ui_game> g_games;
int g_selected = 0;

// QR state
std::string g_qr_text;
uint8_t g_qr[qrcodegen_BUFFER_LEN_MAX];
int g_qr_size = 0;

// Screen & animations
ui_screen g_screen = UI_SHELF;
bool g_quick_menu = false;
float g_fps = 0.0f;
// ---- in-game overlay (state machine: overlay_state.h) ----
overlay_state g_overlay;
ULONGLONG g_overlay_open_ms = 0;       // open-animation clock
ULONGLONG g_overlay_last_draw_ms = 0;  // last composite, either path
ULONGLONG g_overlay_fps_ms = 0;        // FPS window start
ULONGLONG g_session_start_ms = 0;      // guest session start (header clock)
unsigned g_overlay_frames = 0;         // composites in the current window
float g_overlay_fps = 0.0f;            // guest present rate while open
std::mutex g_overlay_draw_mu;          // serializes Present-hook vs loop draws
std::wstring g_sysinfo;
std::vector<ui_setting> g_set_rows;
int g_set_selected = 0;
struct settings_section {
  const wchar_t* title;
  const wchar_t* description;
  std::vector<int> rows;
};
const settings_section k_settings_sections[] = {
    {L"Input", L"Default controls, cursor speed and controller response.", {0, 1, 2, 3, 15}},
    {L"Display",
     L"Frame pacing, render targets, TFX upscaling and on-screen indicators.",
     {12, 13, 18, 19, 29, 30, 31, 32, 33, 34, 35, 36, 37, 9, 10}},
    {L"Appearance", L"Dashboard colors, backgrounds and animation settings.", {26, 22, 23, 24, 25}},
    {L"Audio", L"Audio latency and decoding options for compatible games.", {16, 20}},
    {L"Console", L"Steam, the LAN dashboard and the in-game overlay.", {7, 8, 11, 27}},
    {L"Compatibility", L"Guest OS, memory budget and engine compatibility.", {4, 5, 6, 14, 17}},
    {L"Help & Feedback", L"Tell us what you would like to see or report an issue.",
     {k_feedback_setting_row, 21}},
};

int selected_settings_section() {
  for (int i = 0; i < static_cast<int>(std::size(k_settings_sections)); ++i) {
    const auto& rows = k_settings_sections[i].rows;
    if (std::find(rows.begin(), rows.end(), g_set_selected) != rows.end()) return i;
  }
  return 0;
}

constexpr const wchar_t* k_setting_help[] = {
    L"Auto exposes connected devices. Controller enables a keyboard gamepad when none is "
    L"connected.",
    L"Controls movement speed when a controller drives the pointer.",
    L"Controls scroll speed for the controller wheel shortcut.",
    L"Passes game vibration to a connected controller.",
    L"Reports this Windows version to guest apps.",
    L"Reports a Windows 11 build to compatible guest apps.",
    L"Enables write tracking for guest runtimes that request it.",
    L"Enables Steam account linking on the console.",
    L"Shows the transfer address and QR code on the TV.",
    L"Adds an FPS indicator to the on-screen overlay.",
    L"Shows runtime and console information on the TV.",
    L"Enables the Shift+Tab shortcut for the in-game menu.",
    L"Synchronizes presentation with the display refresh where supported.",
    L"Limits the runtime's target frame rate. Off removes the cap.",
    L"Limits the guest heap inside the console's available memory.",
    L"Ignores small stick movements around the controller's neutral position.",
    L"Sets the requested audio buffer duration.",
    L"Reuses compiled shaders in runtime paths that support caching.",
    L"Sets the render scale used by compatible runtime graphics paths.",
    L"Sets the texture preference used by compatible graphics paths.",
    L"Enables the runtime's FSB5 decoding path.",
    L"Sends anonymous crash codes and launch outcomes to help improve Tiramisu.",
    L"Chooses the dashboard color theme and background tint. Applies immediately.",
    L"Selects the animated background style.",
    L"Adjusts the background brightness from 50% to 100%.",
    L"Animates the dashboard background. Turn off for a calm still frame.",
    L"Preview backgrounds and interactions, edit motion, and save presets.",
    L"Checks GitHub for a newer Tiramisu release at startup and shows what changed.",
    L"Plays the startup animation when opening Tiramisu.",
    L"Enables TFX spatial upscaling (FSR 1 EASU+RCAS, integer, or RCAS-only) on D3D11 guests.",
    L"Selects TFX scaling path: auto, fsr1, integer (pixel-art), or rcas (native sharpen).",
    L"Sets the internal render resolution override when TFX upscaling is active (720p default).",
    L"Adjusts TFX RCAS sharpening intensity from 0 (soft) to 100 (maximum crispness).",
    L"Controls TFX Frame Generation per game: off (default), auto (adaptive), or on (forced).",
    L"Streams the game's video to a PC on the local network. Open the LAN address and /stream in OBS. Video only; audio comes later.",
    L"Sets the captured resolution. Native captures the display size; smaller sizes cost less bandwidth.",
    L"Sets the H.264 bitrate. Higher is sharper and needs more network headroom.",
    L"Sets the capture frame rate. Present follows the game's own frame rate.",
    L"Opens a form for feature requests and bug reports.",
};

std::vector<std::wstring> g_log_tail;
int g_log_scroll_offset = 0;
float g_anim_time = 0.0f;
float g_nav_pill_pos = 0.0f;  // smoothed tab index for fluid sliding pill
float g_intro_t = 0.0f;       // master dashboard opening choreography clock (sec)
float g_tab_t = 0.0f;         // per-screen reveal clock (resets on tab change)
bool g_island_guest_running = false;
std::wstring g_island_running_game;
ULONGLONG g_last_frame_ms = 0;
bool g_boot_was_active = false;
// Smooth Hero banner crossfade when switching selected games
std::string g_hero_cur_key;
std::string g_hero_prev_key;
float g_hero_xfade_t = 1.0f;  // 0.0 -> 1.0 over 0.34s
// Two-step Library Delete confirmation highlight (-1 = idle)
int g_delete_confirm_idx = -1;

// First-run anonymous telemetry opt-in modal
bool g_telemetry_modal = false;
int g_telemetry_modal_sel = 0;  // 0 = Opt in, 1 = No thanks
bool g_update_modal = false;
int g_update_modal_sel = 0;
release_info g_update_info;

// Adaptive input mode (Controller vs KBM)
bool g_controller_active = true;
dashboard_input g_status_input = dashboard_input::none;
controller_battery g_status_battery;
int g_ptr_x = -1000, g_ptr_y = -1000;
bool g_cursor_visible = false;

// Toast notification banner.
// Written by the host loop (ui_toast, from hotkeys/overlay actions) and
// read by the render thread (draw_toast_overlay, ui_render ttl decay).
// A wstring assign racing a c_str() read is a use-after-free, so all
// toast state goes through g_toast_mu; the draw copies it out under the
// lock and renders from the copies, never holding the mutex over D2D.
std::mutex g_toast_mu;
std::wstring g_toast_msg;
float g_toast_ttl = 0.0f;
float g_toast_max = 3.2f;

// Persistent failed-launch card (Home + Library). The toast above is the
// transient half of the same failure; this one stays until dismissed or the
// next launch starts. The wording lives in launch_failure.cpp.
struct launch_failure_card_state {
  bool visible = false;
  bool dismissed = false;  // main.cpp polls this to persist a dismissal
  std::string game;
  std::string detail;
  uint32_t code = 0;
  bool host_fault = false;
  std::string support_why;  // "Supported — ..." / "Not supported — ..." line
};
launch_failure_card_state g_launch_card;

// Full-screen launch loader (see launch_stage.h). The launch path is the only
// writer of the stage machine; this is the presentation layer over it: the
// title and shelf art, the real stage in plain words, and a stage-based bar.
struct launch_loader_state {
  bool visible = false;
  std::wstring title;
  std::string art_key;          // shelf art key (the game name, as the shelf uses)
  launch_stage_snapshot seen;   // last snapshot drawn: drives the audio cues
  float entrance = 0.0f;        // 0 -> 1 over the opening animation
  float shown_progress = 0.0f;  // smoothed bar fill, eased toward the real stage
};
launch_loader_state g_loader;

// Pre-launch verdict badge for the selected game (see launch_verdict.h). The
// shelf presenter reads it once per selection and pushes the finished
// line here, so no frame ever touches profile.json.
launch_verdict_state g_verdict_state = launch_verdict_state::unknown;
std::wstring g_verdict_line;
std::wstring g_verdict_reason;  // plain-words reason under the badge; empty when none

// Crash report viewer opened by the card's View log button.
struct crash_log_state {
  bool open = false;
  std::wstring title;
  std::vector<std::wstring> lines;
  int scroll = 0;
};
crash_log_state g_crash_log;

// Real storage telemetry
double g_storage_used_gb = 0.0;
double g_storage_total_gb = 0.0;
std::vector<std::wstring> g_usb_volumes;
std::vector<ui_usb_item> g_usb_items;
bool g_usb_installing = false;
float g_usb_install_pct = 0.0f;
std::wstring g_usb_install_label;
int g_lib_filter = 0;  // 0 = All Games shelf, 1 = USB / Drives downloads
int g_usb_selected = 0;

// Live upload progress
uint64_t g_upload_done = 0;
uint64_t g_upload_total = 0;
std::wstring g_upload_label;

// Interactive tools list on Tools screen
std::vector<ui_tool_item> g_tools;
int g_tool_selected = 0;
std::wstring g_tool_result;
std::wstring g_tools_title = L"Console Tools";

std::string wstring_to_utf8(const std::wstring& w) {
  if (w.empty()) return {};
  const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(),
                                    nullptr, 0, nullptr, nullptr);
  if (n <= 0) return {};
  std::string s(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr,
                      nullptr);
  return s;
}

std::wstring utf8_to_wstring(const std::string& s) {
  if (s.empty()) return {};
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(),
                                    nullptr, 0);
  if (n <= 0) return std::wstring(s.begin(), s.end());
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
  return w;
}

// Steam state
enum class steam_section { library = 0, store = 1, downloads = 2 };
enum class steam_focus_zone { sidebar = 0, content = 1, detail_overlay = 2 };

steam_section g_steam_section = steam_section::library;
steam_focus_zone g_steam_focus = steam_focus_zone::content;
int g_steam_sidebar_idx = 0;  // Library, Store, Downloads, Search, Friends, Notifications, Re-Link, Sign Out
int g_steam_selected = 0;     // Library grid index into g_steam_library
std::vector<ui_steam_item> g_steam_library;
size_t g_steam_installed = 0;
size_t g_steam_downloading = 0;

bool g_steam_signed_in = false;
uint64_t g_steam_id64 = 0;
std::wstring g_steam_persona;
std::wstring g_steam_status_line = L"Sign in with Steam QR to browse & download purchases";
std::vector<ui_steam_friend> g_steam_friends;
std::vector<ui_steam_ach> g_steam_achs;

// Store section & Detail overlay state
int g_store_category = 0;  // 0=Top Sellers, 1=Specials, 2=New Releases
int g_store_row = 0;       // -1 = category chips focused, >=0 = row index
int g_dl_selected = 0;
bool g_steam_relink_modal = false;

struct steam_store_cat_state {
  bool requested = false;
  bool loading = false;
  bool loaded = false;
  std::string err;
  std::vector<steam_store_item> items;
};
struct steam_appdetail_state {
  bool loading = false;
  bool loaded = false;
  steam_store_item detail;
};
std::mutex g_store_mu;
steam_store_cat_state g_store_cats[3];
std::unordered_map<uint32_t, steam_appdetail_state> g_store_details;

bool g_detail_open = false;
bool g_detail_from_store = false;
uint32_t g_detail_app_id = 0;
steam_store_item g_detail_store_snapshot{};
ui_steam_item g_detail_lib_snapshot{};
bool g_detail_buy_qr = false;
int g_detail_btn = 0;  // 0=primary action, 1=Back

void sync_store_item_with_library(steam_store_item& si) {
  const auto it = std::find_if(g_steam_library.begin(), g_steam_library.end(),
      [&](const ui_steam_item& lib) { return lib.app_id == si.app_id; });
  if (it != g_steam_library.end()) {
    si.owned = true;
    si.installed = it->installed;
    si.downloading = it->downloading;
    si.queued = it->queued;
    si.download_pct = it->download_pct;
    si.status_text = wstring_to_utf8(it->status_str);
  } else {
    si.owned = false;
    si.installed = false;
    si.downloading = false;
    si.queued = false;
    si.download_pct = 0.0f;
  }
}

void ensure_store_category_loaded(int kind, bool force = false) {
  if (kind < 0 || kind > 2) return;
  {
    std::lock_guard<std::mutex> lk(g_store_mu);
    auto& c = g_store_cats[kind];
    if (c.loading) return;
    if (c.loaded) return;
    if (c.requested && !force) return;
    c.requested = true;
    c.loading = true;
    c.err.clear();
  }
  std::thread([kind]() {
    std::vector<steam_store_item> items;
    std::string err;
    const bool ok = steam_client_store_featured(kind, items, err);
    std::lock_guard<std::mutex> lk(g_store_mu);
    auto& c = g_store_cats[kind];
    c.loading = false;
    if (ok) {
      c.loaded = true;
      c.err.clear();
      c.items = std::move(items);
    } else {
      c.loaded = false;
      c.err = err.empty() ? "Failed to load Steam Store" : err;
    }
  }).detach();
}

void ensure_appdetails_loaded(uint32_t app_id) {
  if (app_id == 0) return;
  {
    std::lock_guard<std::mutex> lk(g_store_mu);
    auto& st = g_store_details[app_id];
    if (st.loading || st.loaded) return;
    st.loading = true;
  }
  std::thread([app_id]() {
    steam_store_item detail;
    std::string err;
    const bool ok = steam_client_app_details(app_id, detail, err);
    std::lock_guard<std::mutex> lk(g_store_mu);
    auto& st = g_store_details[app_id];
    st.loading = false;
    if (ok) {
      st.loaded = true;
      st.detail = detail;
      if (!detail.genres.empty()) {
        for (int k = 0; k < 3; ++k) {
          for (auto& item : g_store_cats[k].items) {
            if (item.app_id == app_id && item.genres.empty()) {
              item.genres = detail.genres;
            }
          }
        }
      }
    } else {
      st.loaded = true;
      st.detail = {};
    }
  }).detach();
}

std::vector<ui_steam_item> get_active_steam_downloads() {
  std::vector<ui_steam_item> out;
  for (const auto& item : g_steam_library) {
    if (item.downloading || item.queued) out.push_back(item);
  }
  return out;
}

void select_steam_section(int idx) {
  idx = std::clamp(idx, 0, 2);
  g_steam_section = static_cast<steam_section>(idx);
  if (g_steam_section == steam_section::store) {
    ensure_store_category_loaded(g_store_category, false);
  }
}

int current_store_count() {
  std::lock_guard<std::mutex> lk(g_store_mu);
  return static_cast<int>(g_store_cats[g_store_category].items.size());
}

void open_steam_detail_from_library(const ui_steam_item& item) {
  g_detail_open = true;
  g_detail_from_store = false;
  g_detail_app_id = item.app_id;
  g_detail_lib_snapshot = item;
  g_detail_store_snapshot = {};
  g_detail_buy_qr = false;
  g_detail_btn = 0;
  g_steam_focus = steam_focus_zone::detail_overlay;
  ui_sfx_confirm();
}

void open_steam_detail_from_store(const steam_store_item& item) {
  g_detail_open = true;
  g_detail_from_store = true;
  g_detail_app_id = item.app_id;
  g_detail_store_snapshot = item;
  g_detail_lib_snapshot = {};
  g_detail_buy_qr = false;
  g_detail_btn = 0;
  g_steam_focus = steam_focus_zone::detail_overlay;
  ensure_appdetails_loaded(item.app_id);
  ui_sfx_confirm();
}

int g_qm_selected = 0;

// Scale helpers anchored to 1440x810 design coordinates (16:9)
inline float sx(float v) { return v * (g_w / 1440.0f); }
inline float sy(float v) { return v * (g_h / 810.0f); }
inline float sc(float v) { return v * std::min(g_w / 1440.0f, g_h / 810.0f); }

inline bool ptr_in(float l, float t, float w, float h) {
  return !g_controller_active && g_ptr_x >= l && g_ptr_y >= t &&
         g_ptr_x < l + w && g_ptr_y < t + h;
}

inline float ease_out_quart(float p) {
  const float inv = 1.0f - std::clamp(p, 0.0f, 1.0f);
  return 1.0f - inv * inv * inv * inv;
}

// Hardware-accelerated Direct2D entrance choreography scope (slide + scale + fade).
// Zero-cost fast path once settled (clock >= delay + dur).
struct anim_scope {
  bool transformed = false;
  bool pushed = false;
  bool visible = true;
  D2D1::Matrix3x2F prev_xf = D2D1::Matrix3x2F::Identity();

  anim_scope(float clock, float delay, float dur, float dx, float dy,
             float scale_from = 1.0f, float cx = 0.0f, float cy = 0.0f) {
    if (motion::reduced() || clock >= delay + dur)
      return;
    if (clock <= delay) {
      visible = false;
      return;
    }
    const float p =
        std::clamp((clock - delay) / std::max(0.01f, dur), 0.0f, 1.0f);
    const float e = ease_out_quart(p);
    const float alpha = std::clamp(p * 1.45f, 0.0f, 1.0f);
    const float tx = dx * (1.0f - e);
    const float ty = dy * (1.0f - e);
    const float s = scale_from + (1.0f - scale_from) * e;

    g_ctx->GetTransform(&prev_xf);
    D2D1::Matrix3x2F xf = D2D1::Matrix3x2F::Translation(tx, ty);
    if (fabsf(s - 1.0f) > 0.0005f) {
      xf = D2D1::Matrix3x2F::Scale(s, s, D2D1::Point2F(cx, cy)) * xf;
    }
    g_ctx->SetTransform(xf * prev_xf);
    transformed = true;

    if (alpha < 1.0f) {
      D2D1_LAYER_PARAMETERS1 lp = D2D1::LayerParameters1(
          D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
          D2D1::IdentityMatrix(), alpha, nullptr, D2D1_LAYER_OPTIONS1_NONE);
      g_ctx->PushLayer(lp, nullptr);
      pushed = true;
    }
  }

  ~anim_scope() {
    if (pushed) g_ctx->PopLayer();
    if (transformed) g_ctx->SetTransform(prev_xf);
  }
};

void text_out(IDWriteTextFormat* fmt, float x, float y, float w, float h,
              const wchar_t* s, ID2D1Brush* br,
              DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING,
              DWRITE_PARAGRAPH_ALIGNMENT valign = DWRITE_PARAGRAPH_ALIGNMENT_NEAR) {
  if (!fmt || !s || !br || w <= 1.0f || h <= 1.0f) return;
  fmt->SetTextAlignment(align);
  fmt->SetParagraphAlignment(valign);
  D2D1_RECT_F r{x, y, x + w, y + h};
  g_ctx->DrawText(s, (UINT32)wcslen(s), fmt, r, br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

// Strict single-line text with DirectWrite ellipsis trimming ("...") so text
// NEVER wraps out of its container or clips ugly mid-glyph.
void text_out_line(IDWriteTextFormat* fmt, float x, float y, float w, float h,
                   const wchar_t* s, ID2D1Brush* br,
                   DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING,
                   DWRITE_PARAGRAPH_ALIGNMENT valign = DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
                   bool shadow = false) {
  if (!fmt || !s || !br || !g_dw || w <= 2.0f || h <= 2.0f) return;
  const UINT32 len = (UINT32)wcslen(s);
  if (len == 0) return;
  const std::wstring_view text(s, len);
  const bool cache = t_host_draw && len <= 512;
  IDWriteTextLayout* layout = cache ? g_dashboard_text.find(fmt, w, h, align, valign, text) : nullptr;
  winrt::com_ptr<IDWriteTextLayout> created;
  if (!layout) {
    if (FAILED(g_dw->CreateTextLayout(s, len, fmt, w, h, created.put())) || !created) {
      text_out(fmt, x, y, w, h, s, br, align, valign);
      return;
    }
    layout = created.get();
    layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    layout->SetTextAlignment(align);
    layout->SetParagraphAlignment(valign);
    winrt::com_ptr<IDWriteInlineObject> ell;
    if (SUCCEEDED(g_dw->CreateEllipsisTrimmingSign(fmt, ell.put())) && ell) {
      DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
      if (SUCCEEDED(layout->SetTrimming(&tr, ell.get())) && cache)
        g_dashboard_text.remember(fmt, w, h, align, valign, text, created);
    }
  }
  if (shadow && g_br_shadow) {
    g_ctx->DrawTextLayout({x, y + sc(2.0f)}, layout, g_br_shadow,
                          D2D1_DRAW_TEXT_OPTIONS_CLIP);
  }
  g_ctx->DrawTextLayout({x, y}, layout, br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

float measure_text_width(IDWriteTextFormat* fmt, const wchar_t* s) {
  if (!fmt || !s || !g_dw || !*s) return 0.0f;
  IDWriteTextLayout* layout = nullptr;
  if (FAILED(g_dw->CreateTextLayout(s, (UINT32)wcslen(s), fmt, 4096.0f, 200.0f,
                                    &layout)) ||
      !layout)
    return 0.0f;
  layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
  DWRITE_TEXT_METRICS m{};
  layout->GetMetrics(&m);
  layout->Release();
  return m.widthIncludingTrailingWhitespace;
}

float measure_text_height(IDWriteTextFormat* fmt, const wchar_t* s, float max_w) {
  if (!fmt || !s || !*s || max_w <= 1.0f) return 0.0f;
  auto fallback_height = [&]() {
    int lines = 1;
    for (const wchar_t* p = s; *p; ++p) {
      if (*p == L'\n') ++lines;
    }
    return lines * fmt->GetFontSize() * 1.4f;
  };
  if (!g_dw) return fallback_height();
  IDWriteTextLayout* layout = nullptr;
  if (FAILED(g_dw->CreateTextLayout(s, (UINT32)wcslen(s), fmt, max_w, 4096.0f,
                                    &layout)) ||
      !layout) {
    return fallback_height();
  }
  layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
  layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
  layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
  DWRITE_TEXT_METRICS m{};
  const HRESULT hr = layout->GetMetrics(&m);
  layout->Release();
  return SUCCEEDED(hr) ? std::ceil(m.height) : fallback_height();
}

void fill_rrect(float x, float y, float w, float h, float rad, ID2D1Brush* br) {
  D2D1_ROUNDED_RECT rr{{x, y, x + w, y + h}, rad, rad};
  g_ctx->FillRoundedRectangle(&rr, br);
}

void stroke_rrect(float x, float y, float w, float h, float rad, ID2D1Brush* br,
                  float stroke_w = 1.2f) {
  D2D1_ROUNDED_RECT rr{{x, y, x + w, y + h}, rad, rad};
  g_ctx->DrawRoundedRectangle(&rr, br, stroke_w);
}

// Brushes belong to the D2D context. Reposition the same brush for each draw.
template <size_t N>
ID2D1LinearGradientBrush* position_gradient(winrt::com_ptr<ID2D1LinearGradientBrush>& brush,
    const D2D1_GRADIENT_STOP (&stops)[N], D2D1_POINT_2F start, D2D1_POINT_2F end) {
  if (!brush) {
    winrt::com_ptr<ID2D1GradientStopCollection> colors;
    if (FAILED(g_ctx->CreateGradientStopCollection(stops, N, colors.put())) ||
        FAILED(g_ctx->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties(start, end), colors.get(), brush.put())))
      return nullptr;
  } else {
    brush->SetStartPoint(start);
    brush->SetEndPoint(end);
  }
  return brush.get();
}

void draw_top_specular_rim(float x, float y, float w, float rad, float alpha = 0.24f) {
  if (!motion::enabled(motion::glass)) return;
  const float inset = std::min(rad * 0.85f, w * 0.22f);
  const D2D1_GRADIENT_STOP st[3] = {
      {0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f)},
      {0.5f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f)},
      {1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f)}};
  if (auto* brush = position_gradient(g_specular_rim, st,
          {x + inset, y + 1.0f}, {x + w - inset, y + 1.0f})) {
    brush->SetOpacity(alpha);
    g_ctx->DrawLine({x + inset, y + sc(1.2f)}, {x + w - inset, y + sc(1.2f)},
                    brush, sc(1.4f));
  }
}

[[maybe_unused]] void draw_scrollbar(float x, float y, float h, int start, int vis, int total) {
  if (total <= vis || vis <= 0 || h <= 20.0f) return;
  const float trk_w = sx(5.0f);
  fill_rrect(x, y, trk_w, h, trk_w * 0.5f, g_br_pill_bg);
  const float thumb_h = std::max(sy(28.0f), h * ((float)vis / (float)total));
  const float max_start = (float)std::max(1, total - vis);
  const float thumb_y = y + (h - thumb_h) * ((float)start / max_start);
  fill_rrect(x, thumb_y, trk_w, thumb_h, trk_w * 0.5f, g_br_accent);
}

#include "dashboard_motion_drawing.inl"

void draw_surface(float x, float y, float w, float h, float rad = 12.0f,
                  bool focused = false) {
  const float r = sc(std::min(rad, 12.0f));
  fill_rrect(x, y, w, h, r, focused ? g_br_glass2 : g_br_glass);
  if (motion::enabled(motion::glass)) {
    const float sweep = .5f + .5f * std::sin(g_anim_time * .33f);
    draw_top_specular_rim(x, y, w, r, .10f + sweep * .25f);
  }
  stroke_rrect(x, y, w, h, r, focused ? g_br_accent : g_br_border,
               focused ? sc(2.2f) : sc(1.0f));
}

void draw_primary_control(float x, float y, float w, float h) {
  fill_rrect(x, y, w, h, std::min(sc(7.0f), h * .5f), g_br_accent);
}

// Crisp Xbox Controller face button badge (ONLY drawn when controller active!)
void draw_xbox_btn(float cx, float cy, float radius, wchar_t letter,
                   ID2D1SolidColorBrush* fill_br, bool dark_text = true) {
  if (!g_controller_active) return;
  D2D1_ELLIPSE el{{cx, cy}, radius, radius};
  g_ctx->FillEllipse(&el, fill_br);
  wchar_t s[2] = {letter, 0};
  text_out(g_f_btn, cx - radius, cy - radius, radius * 2.0f, radius * 2.0f, s,
           dark_text ? g_br_ink : g_br_white, DWRITE_TEXT_ALIGNMENT_CENTER,
           DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

// Bumper pill badge [LB] / [RB] (ONLY drawn when controller active!)
void draw_bumper_pill(float x, float y, float w, float h, const wchar_t* label) {
  if (!g_controller_active) return;
  fill_rrect(x, y, w, h, h * 0.45f, g_br_pill_bg);
  stroke_rrect(x, y, w, h, h * 0.45f, g_br_border_hi, sc(1.0f));
  text_out(g_f_btn, x, y, w, h, label, g_br_sub, DWRITE_TEXT_ALIGNMENT_CENTER,
           DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

template <typename GetterFn>
ID2D1Bitmap* get_cached_art_bitmap(const std::string& key_utf8,
                                   std::unordered_map<std::string, gpu_cover>& map,
                                   GetterFn getter) {
  if (key_utf8.empty() || !g_ctx) return nullptr;
  std::vector<uint8_t> bgra;
  unsigned w = 0, h = 0;
  uint64_t ver = 0;
  auto it = map.find(key_utf8);
  if (!getter(key_utf8, nullptr, &w, &h, &ver)) {
    return (it != map.end()) ? it->second.bmp : nullptr;
  }
  if (it != map.end() && it->second.bmp && it->second.version == ver &&
      it->second.w == w && it->second.h == h) {
    return it->second.bmp;
  }
  if (!getter(key_utf8, &bgra, &w, &h, &ver) || w == 0 || h == 0) {
    return nullptr;
  }
  D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                        D2D1_ALPHA_MODE_PREMULTIPLIED));
  ID2D1Bitmap* bmp = nullptr;
  if (SUCCEEDED(g_ctx->CreateBitmap(D2D1::SizeU(w, h), bgra.data(), w * 4,
                                    props, &bmp))) {
    auto& entry = map[key_utf8];
    if (entry.bmp) entry.bmp->Release();
    entry.bmp = bmp;
    entry.version = ver;
    entry.w = w;
    entry.h = h;
    return bmp;
  }
  return nullptr;
}

// Fetch or lazily upload a game's cover art bitmap to Direct2D
ID2D1Bitmap* get_cover_bitmap(const std::string& key_utf8) {
  return get_cached_art_bitmap(key_utf8, g_cover_bmps, cover_art_get_bgra);
}

// Fetch or lazily upload a game's HD Hero banner bitmap (1920px library_hero / 1080p art)
ID2D1Bitmap* get_hero_bitmap(const std::string& key_utf8) {
  return get_cached_art_bitmap(key_utf8, g_hero_bmps, cover_art_get_hero_bgra);
}

// Fetch or lazily upload a game's Steam portrait capsule bitmap (2:3)
ID2D1Bitmap* get_portrait_bitmap(const std::string& key_utf8) {
  return get_cached_art_bitmap(key_utf8, g_portrait_bmps,
                               cover_art_get_portrait_bgra);
}

// Draw bitmap aspect-filled inside a clipped rounded rectangle.
void draw_clipped_cover(ID2D1Bitmap* bmp, float x, float y, float w, float h, float rad,
                        float opacity = 1.0f, bool bottom_scrim = false, bool tilted = false) {
  if (!bmp || !g_factory) return;
  ID2D1RoundedRectangleGeometry* geom = nullptr;
  D2D1_ROUNDED_RECT rr{{x, y, x + w, y + h}, rad, rad};
  if (FAILED(g_factory->CreateRoundedRectangleGeometry(&rr, &geom))) return;

  D2D1_LAYER_PARAMETERS1 lp = D2D1::LayerParameters1(
      D2D1::RectF(x, y, x + w, y + h), geom, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
      D2D1::IdentityMatrix(), opacity, nullptr, D2D1_LAYER_OPTIONS1_NONE);
  g_ctx->PushLayer(lp, nullptr);

  const D2D1_SIZE_F bs = bmp->GetSize();
  const float dst_ar = w / std::max(1.0f, h);
  const float src_ar = bs.width / std::max(1.0f, bs.height);
  D2D1_RECT_F src{0, 0, bs.width, bs.height};
  if (src_ar > dst_ar) {
    float nw = bs.height * dst_ar;
    src.left = (bs.width - nw) * 0.5f;
    src.right = src.left + nw;
  } else {
    float nh = bs.width / dst_ar;
    src.top = (bs.height - nh) * 0.5f;
    src.bottom = src.top + nh;
  }
  D2D1_RECT_F dst{x, y, x + w, y + h};
  if (tilted && motion::enabled(motion::tilt)) {
    float u = g_controller_active ? .5f : std::clamp(2 * (g_ptr_x - x) / w - 1, -1.f, 1.f);
    float v = g_controller_active ? -.3f : std::clamp(2 * (g_ptr_y - y) / h - 1, -1.f, 1.f);
    auto perspective = D2D1::Matrix4x4F::Translation(-x - w * .5f, -y - h * .5f, 0) *
                       D2D1::Matrix4x4F::RotationY(u * 7) * D2D1::Matrix4x4F::RotationX(-v * 5) *
                       D2D1::Matrix4x4F::PerspectiveProjection(std::max(w, h) * 2) *
                       D2D1::Matrix4x4F::Translation(x + w * .5f, y + h * .5f, 0);
    // Match the perspective bitmap path's linear sampling on Xbox.
    g_ctx->DrawBitmap(bmp, &dst, 1, D2D1_INTERPOLATION_MODE_LINEAR, &src, &perspective);
  } else {
    const auto filter = g_last_gen_ui ? D2D1_INTERPOLATION_MODE_LINEAR
                                      : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC;
    g_ctx->DrawBitmap(bmp, &dst, 1, filter, &src);
  }

  if (bottom_scrim) {
    // Seamless bottom title scrim clipped strictly inside the card's rounded corners
    const D2D1_GRADIENT_STOP bfade[3] = {
        {0.00f, D2D1::ColorF(0.03f, 0.04f, 0.06f, 0.00f)},
        {0.55f, D2D1::ColorF(0.03f, 0.04f, 0.06f, 0.34f)},
        {1.00f, D2D1::ColorF(0.02f, 0.03f, 0.05f, 0.86f)}};
    if (auto* brush = position_gradient(g_cover_scrim, bfade, {x, y + h * 0.42f}, {x, y + h}))
      g_ctx->FillRectangle(D2D1::RectF(x, y + h * 0.42f, x + w, y + h), brush);
  }

  g_ctx->PopLayer();
  geom->Release();
}

// Keep Steam's blue accent on a matte canvas.
void draw_steam_background() {
  g_ctx->Clear(D2D1::ColorF(0x131a20));
}

// Subtle scrim over the optional procedural background.
void draw_ambient_background() {
  if (motion::session.current().effect == motion::classic && trt_settings_bg_style() == 2) return;
  const D2D1_GRADIENT_STOP st[2] = {
      {0.0f, D2D1::ColorF(0.03f, 0.035f, 0.05f, 0.16f)},
      {1.0f, D2D1::ColorF(0.03f, 0.035f, 0.05f, 0.0f)}};
  if (auto* brush = position_gradient(g_ambient_scrim, st, {0, 0}, {0, sy(90.0f)}))
    g_ctx->FillRectangle(D2D1::RectF(0, 0, g_w, sy(90.0f)), brush);
}

// Cache a unit-size outline so resizing and theme changes only affect the draw.
void draw_wifi_icon(float cx, float cy, float size, bool online) {
  ID2D1SolidColorBrush* br = online ? g_br_white : g_br_dim;
  D2D1_ELLIPSE dot{{cx, cy + size * 0.34f}, size * 0.10f, size * 0.10f};
  g_ctx->FillEllipse(&dot, br);
  if (!g_factory || size <= 0) return;
  if (!g_wifi_arcs) {
    winrt::com_ptr<ID2D1PathGeometry> arcs;
    winrt::com_ptr<ID2D1GeometrySink> sink;
    if (FAILED(g_factory->CreatePathGeometry(arcs.put())) || FAILED(arcs->Open(sink.put())))
      return;
    for (float r : {0.28f, 0.50f, 0.72f}) {
      const float d = r * 0.707f;
      sink->BeginFigure({-d, 0.34f - d}, D2D1_FIGURE_BEGIN_HOLLOW);
      sink->AddArc(D2D1::ArcSegment({d, 0.34f - d}, {r, r}, 0.0f,
          D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
      sink->EndFigure(D2D1_FIGURE_END_OPEN);
    }
    if (FAILED(sink->Close())) return;
    g_wifi_arcs = std::move(arcs);
  }
  motion_transform icon(D2D1::Matrix3x2F::Scale(size, size) *
                        D2D1::Matrix3x2F::Translation(cx, cy));
  g_ctx->DrawGeometry(g_wifi_arcs.get(), br, sc(2.4f) / size);
}

// Draw crisp QR code centered inside (box_x, box_y, box_size, box_size)
void draw_qr_modules(const uint8_t* qr, int qr_size, float box_x, float box_y,
                     float box_size) {
  if (qr_size <= 0 || !qr) return;
  const float cell = std::floor(box_size / (float)(qr_size + 6));
  if (cell < 1.0f) return;
  const float q = cell * (float)qr_size;
  const float pad = cell * 3.0f;
  const float total = q + 2.0f * pad;
  const float qx = std::floor(box_x + (box_size - total) * 0.5f) + pad;
  const float qy = std::floor(box_y + (box_size - total) * 0.5f) + pad;

  ID2D1SolidColorBrush* wbr = nullptr;
  ID2D1SolidColorBrush* bbr = nullptr;
  g_ctx->CreateSolidColorBrush(D2D1::ColorF(0.97f, 0.96f, 0.96f, 1.0f), &wbr);
  g_ctx->CreateSolidColorBrush(D2D1::ColorF(0.05f, 0.05f, 0.07f, 1.0f), &bbr);
  if (wbr && bbr) {
    D2D1_ROUNDED_RECT bg{{qx - pad, qy - pad, qx + q + pad, qy + q + pad},
                         sc(14.0f), sc(14.0f)};
    g_ctx->FillRoundedRectangle(&bg, wbr);
    for (int yy = 0; yy < qr_size; ++yy) {
      for (int xx = 0; xx < qr_size; ++xx) {
        if (qrcodegen_getModule(qr, xx, yy)) {
          D2D1_RECT_F c{qx + xx * cell, qy + yy * cell,
                        qx + (xx + 1) * cell, qy + (yy + 1) * cell};
          g_ctx->FillRectangle(&c, bbr);
        }
      }
    }
  }
  if (wbr) wbr->Release();
  if (bbr) bbr->Release();
}

void draw_qr_in_box(float box_x, float box_y, float box_size) {
  draw_qr_modules(g_qr, g_qr_size, box_x, box_y, box_size);
}

void draw_qr_for_text(const std::string& qr_text, float box_x, float box_y,
                      float box_size) {
  if (qr_text.empty()) return;
  static std::string s_last_text;
  static uint8_t s_qr_buf[qrcodegen_BUFFER_LEN_MAX];
  static int s_qr_sz = 0;
  if (s_last_text != qr_text) {
    s_last_text = qr_text;
    s_qr_sz = 0;
    uint8_t work[qrcodegen_BUFFER_LEN_MAX];
    if (qrcodegen_encodeText(qr_text.c_str(), work, s_qr_buf,
                             qrcodegen_Ecc_MEDIUM, qrcodegen_VERSION_MIN,
                             qrcodegen_VERSION_MAX, qrcodegen_Mask_AUTO, true)) {
      s_qr_sz = qrcodegen_getSize(s_qr_buf);
    }
  }
  draw_qr_modules(s_qr_buf, s_qr_sz, box_x, box_y, box_size);
}

enum class island_ctx_kind { none = 0, steam_download = 1, guest_running = 2 };

struct island_context {
  island_ctx_kind kind = island_ctx_kind::none;
  std::wstring label;
  wchar_t pct_buf[16]{};
  float progress = 0.0f;
  bool queued = false;
};

island_context resolve_island_context() {
  island_context ctx;
  const auto dls = get_active_steam_downloads();
  if (!dls.empty()) {
    const ui_steam_item* active = &dls.front();
    for (const auto& item : dls) {
      if (item.downloading) {
        active = &item;
        break;
      }
    }
    ctx.kind = island_ctx_kind::steam_download;
    ctx.label = active->title.empty() ? L"Downloading" : active->title;
    ctx.queued = !active->downloading && active->queued;
    ctx.progress = ctx.queued ? 0.0f : std::clamp(active->download_pct, 0.0f, 1.0f);
    swprintf(ctx.pct_buf, 16, L"%d%%",
             ctx.queued ? 0 : (int)std::lround(ctx.progress * 100.0f));
    return ctx;
  }
  if (g_island_guest_running) {
    ctx.kind = island_ctx_kind::guest_running;
    ctx.label = g_island_running_game.empty() ? L"Game Running" : g_island_running_game;
    return ctx;
  }
  return ctx;
}

// Shared Home grid column geometry (one source of truth for top bars & Home grid)
struct home_columns {
  float pad_x, gap, full_w, hero_w, right_x, right_w;
};

home_columns get_home_columns() {
  const float pad_x = sx(44.0f);
  const float gap = sx(18.0f);
  const float full_w = g_w - 2.0f * pad_x;
  const float hero_w = full_w * 0.742f;
  const float right_x = pad_x + hero_w + gap;
  const float right_w = full_w - hero_w - gap;
  return {pad_x, gap, full_w, hero_w, right_x, right_w};
}

// Layout geometry constants (1440x810 design grid matching TopNavigation.tsx & App.tsx)
struct nav_layout {
  float nav_x, nav_y, nav_w, nav_h;
  float tab_w;
  // Top-right Status Island geometry (shared by draw_top_navigation & ui_hit_test)
  float island_x, island_y, island_w, island_h;
  float end_pad, gap;
  float ctx_x, ctx_w;
  float div_x;
  float clock_x, clock_w;
  float wifi_cx, wifi_cy, wifi_size;
  float wifi_hit_x, wifi_hit_y, wifi_hit_w, wifi_hit_h;
  float av_x, av_y, av_sz;
  wchar_t time_buf[32]{};
  wchar_t date_buf[32]{};
  island_context ctx;
};

nav_layout get_nav_layout() {
  nav_layout n{};
  const home_columns cols = get_home_columns();
  const float bumper_reserve = g_controller_active ? sx(48.0f) : 0.0f;
  n.nav_x = cols.pad_x + bumper_reserve;
  n.nav_y = sy(26.0f);
  n.nav_w = cols.hero_w - bumper_reserve * 2.0f;
  n.nav_h = sy(58.0f);
  n.tab_w = n.nav_w / (float)UI_TAB_COUNT;

  SYSTEMTIME st{};
  GetLocalTime(&st);
  int hr12 = st.wHour % 12;
  if (hr12 == 0) hr12 = 12;
  const wchar_t* ampm = (st.wHour >= 12) ? L"PM" : L"AM";
  static const wchar_t* kDays[7] = {L"Sun", L"Mon", L"Tue", L"Wed", L"Thu", L"Fri", L"Sat"};
  static const wchar_t* kMons[12] = {L"Jan", L"Feb", L"Mar", L"Apr", L"May", L"Jun",
                                     L"Jul", L"Aug", L"Sep", L"Oct", L"Nov", L"Dec"};
  swprintf(n.time_buf, 32, L"%d:%02d %s", hr12, (int)st.wMinute, ampm);
  swprintf(n.date_buf, 32, L"%s, %s %d", kDays[st.wDayOfWeek % 7],
           kMons[(st.wMonth >= 1 && st.wMonth <= 12) ? st.wMonth - 1 : 0],
           (int)st.wDay);

  // Keep the neighboring metrics in place as the time and date change.
  n.clock_w = sx(89.0f);

  // Fixed island matching the Home right column [right_x, right_x + right_w]
  n.island_x = cols.right_x;
  n.island_y = n.nav_y;
  n.island_w = cols.right_w;
  n.island_h = n.nav_h;
  n.end_pad = sx(15.0f);
  n.gap = sx(12.0f);

  // Clock block left-aligned at island's left padding
  n.clock_x = n.island_x + n.end_pad;

  // Mascot avatar inset sx(5) from island's right edge, vertically centered
  n.av_sz = sc(48.0f);
  n.av_x = n.island_x + n.island_w - sx(5.0f) - n.av_sz;
  n.av_y = n.island_y + (n.island_h - n.av_sz) * 0.5f;

  // Wi-Fi icon immediately left of the logo.
  n.wifi_size = sc(26.0f);
  const float wifi_w = sc(28.0f);
  n.wifi_cx = n.av_x - n.gap - wifi_w * 0.5f;
  n.wifi_cy = n.island_y + n.island_h * 0.5f;
  n.wifi_hit_w = wifi_w + n.gap;
  n.wifi_hit_h = n.island_h;
  n.wifi_hit_x = n.wifi_cx - n.wifi_hit_w * 0.5f;
  n.wifi_hit_y = n.island_y;

  // Context segment occupies the middle space between clock block and Wi-Fi icon
  n.ctx = resolve_island_context();
  const float clock_right = n.clock_x + n.clock_w;
  const float wifi_left = n.wifi_cx - wifi_w * 0.5f;
  const float div_w = sc(1.0f);
  const float div_gap = sx(8.0f);
  const float right_gap = sx(8.0f);
  n.div_x = clock_right + div_gap + div_w * 0.5f;
  n.ctx_x = n.div_x + div_w * 0.5f + div_gap;
  n.ctx_w = std::max(0.0f, (wifi_left - right_gap) - n.ctx_x);
  return n;
}

void draw_status_divider(float x, const nav_layout& nl) {
  g_ctx->DrawLine({x, nl.island_y + sy(12.0f)},
                  {x, nl.island_y + nl.island_h - sy(12.0f)},
                  g_br_border, sc(1.0f));
}

void draw_keyboard_mouse_status(float x, float center_y, float width) {
  const float unit = std::min(sc(1.0f), width / 47.0f);
  const float stroke = 1.4f * unit;
  const float top = center_y - 8.0f * unit;
  stroke_rrect(x + unit, top, 28.0f * unit, 16.0f * unit, 2.5f * unit,
               g_br_white, stroke);
  for (int key = 0; key < 4; ++key) {
    const float key_x = x + (5.0f + 5.5f * key) * unit;
    fill_rrect(key_x, top + 4.2f * unit, 3.0f * unit, 2.0f * unit, unit, g_br_sub);
  }
  fill_rrect(x + 7.0f * unit, top + 9.4f * unit, 16.0f * unit, 2.0f * unit, unit, g_br_sub);

  const float mouse_x = x + 34.0f * unit;
  stroke_rrect(mouse_x, top - .5f * unit, 12.0f * unit, 17.0f * unit, 6.0f * unit,
               g_br_white, stroke);
  fill_rrect(mouse_x + 5.1f * unit, top + 3.0f * unit, 1.8f * unit, 4.3f * unit,
             unit, g_br_sub);
}

void draw_controller_power(float x, float y, const controller_battery& battery) {
  const float unit = sc(1.0f);
  const float stroke = sc(1.4f);
  if (battery.power == controller_power::wired) {
    g_ctx->DrawLine({x + 5 * unit, y + unit}, {x + 5 * unit, y + 5 * unit}, g_br_sub, stroke);
    g_ctx->DrawLine({x + 11 * unit, y + unit}, {x + 11 * unit, y + 5 * unit}, g_br_sub, stroke);
    stroke_rrect(x + 3 * unit, y + 5 * unit, 10 * unit, 6 * unit, unit, g_br_sub, stroke);
    g_ctx->DrawLine({x + 8 * unit, y + 11 * unit}, {x + 8 * unit, y + 15 * unit}, g_br_sub, stroke);
    return;
  }

  auto* color = battery.charging ? g_br_accent : g_br_sub;
  stroke_rrect(x, y + 3 * unit, 17 * unit, 9 * unit, 1.5f * unit, color, stroke);
  fill_rrect(x + 18 * unit, y + 5.5f * unit, 2 * unit, 4 * unit, unit, color);
  if (battery.charging) {
    g_ctx->DrawLine({x + 10 * unit, y + 4.5f * unit}, {x + 7 * unit, y + 8 * unit}, color, stroke);
    g_ctx->DrawLine({x + 7 * unit, y + 8 * unit}, {x + 10 * unit, y + 8 * unit}, color, stroke);
    g_ctx->DrawLine({x + 10 * unit, y + 8 * unit}, {x + 7.5f * unit, y + 11 * unit}, color, stroke);
    return;
  }
  float fill = battery.percent >= 0 ? battery.percent / 100.0f : 0.0f;
  if (battery.power == controller_power::low) fill = .25f;
  if (battery.power == controller_power::medium) fill = .6f;
  if (battery.power == controller_power::full) fill = 1.f;
  if (fill > 0) fill_rrect(x + 2.5f * unit, y + 5.5f * unit, 12 * unit * fill,
                          4 * unit, unit, color);
}

void draw_dashboard_metrics(const nav_layout& nl) {
  const float label_y = nl.island_y + sy(5.0f);
  const float value_y = nl.island_y + sy(24.0f);
  float input_x = nl.ctx_x;
  const float right = nl.ctx_x + nl.ctx_w;
  if (trt_settings_show_fps() && nl.ctx_w >= sx(88.0f)) {
    const float fps_w = sx(42.0f);
    wchar_t fps[12] = L"\u2014";
    if (g_fps > 0.0f) swprintf(fps, std::size(fps), L"%.0f", g_fps);
    text_out_line(g_f_small, nl.ctx_x, label_y, fps_w, sy(19.0f), L"FPS", g_br_dim);
    text_out_line(g_f_nav, nl.ctx_x, value_y, fps_w, sy(25.0f), fps, g_br_white);
    draw_status_divider(nl.ctx_x + fps_w, nl);
    input_x += fps_w + sx(8.0f);
  }

  const bool pad = g_status_input == dashboard_input::controller;
  const bool charging_only = pad && g_status_battery.charging && g_status_battery.percent < 0;
  text_out_line(g_f_small, input_x, label_y, right - input_x, sy(19.0f),
                charging_only ? L"Charging" : pad ? L"PAD" : L"INPUT", g_br_dim);
  if (g_status_input == dashboard_input::keyboard_mouse) {
    draw_keyboard_mouse_status(input_x, value_y + sy(13.0f), right - input_x);
    return;
  }
  const wchar_t* input_value = L"\u2014";
  wchar_t percent[8]{};
  if (pad) {
    const auto& battery = g_status_battery;
    switch (battery.power) {
      case controller_power::wired: input_value = L"USB"; break;
      case controller_power::empty: input_value = L"Empty"; break;
      case controller_power::low: input_value = L"Low"; break;
      case controller_power::medium: input_value = L"Med"; break;
      case controller_power::full: input_value = L"Full"; break;
      default: input_value = charging_only ? L"" : L"Ready"; break;
    }
    if (battery.percent >= 0) {
      swprintf(percent, std::size(percent), L"%d%%", battery.percent);
      input_value = percent;
    }
    if (battery.percent >= 0 || battery.charging || battery.power != controller_power::unknown) {
      draw_controller_power(input_x, value_y + sy(5.0f), battery);
      input_x += sc(24.0f);
    }
  }
  text_out_line(pad ? g_f_small : g_f_nav, input_x, value_y, right - input_x,
                sy(25.0f), input_value, g_br_white);
}

void draw_top_navigation() {
  const nav_layout nl = get_nav_layout();
  const int target_tab = (g_screen < UI_TAB_COUNT) ? (int)g_screen : 0;
  if (motion::enabled(motion::elastic) || motion::enabled(motion::fluid_tabs)) {
    nav_spring.step(float(target_tab), motion::delta, motion::session.current());
    g_nav_pill_pos = nav_spring.pos;
  } else {
    g_nav_pill_pos = motion::reduced() ? float(target_tab)
                                       : g_nav_pill_pos + (target_tab - g_nav_pill_pos) * .25f;
    nav_spring = {g_nav_pill_pos, 0};
  }
  if (fabsf((float)target_tab - g_nav_pill_pos) < 0.005f) {
    g_nav_pill_pos = (float)target_tab;
  }

  // Group 1: Top Navigation Capsule drops smoothly from top
  {
    anim_scope nav_a(g_intro_t, 0.00f, 0.48f, 0.0f, -sy(38.0f), 0.985f,
                     nl.nav_x + nl.nav_w * 0.5f, nl.nav_y + nl.nav_h * 0.5f);
    if (nav_a.visible) {
      // Optional [LB] / [RB] shoulder bumper badges ONLY when controller active
      if (g_controller_active) {
        draw_bumper_pill(nl.nav_x - sx(48.0f), nl.nav_y + sy(12.0f), sx(40.0f), sy(34.0f), L"LB");
        draw_bumper_pill(nl.nav_x + nl.nav_w + sx(8.0f), nl.nav_y + sy(12.0f),
                         sx(40.0f), sy(34.0f), L"RB");
      }

      draw_surface(nl.nav_x, nl.nav_y, nl.nav_w, nl.nav_h, 10.0f);

      const float inset = sc(7.0f);
      const float pill_x =
          nl.nav_x + inset + g_nav_pill_pos * (nl.nav_w - 2.0f * inset) / (float)UI_TAB_COUNT;
      const float pill_w = (nl.nav_w - 2.0f * inset) / (float)UI_TAB_COUNT;
      const float stretch = motion::enabled(motion::fluid_tabs)
                                ? std::min(sc(17.f), std::abs(nav_spring.velocity) * sc(3))
                                : 0;
      draw_primary_control(pill_x - stretch * .5f, nl.nav_y + inset, pill_w + stretch,
                          nl.nav_h - 2.0f * inset);

      // 5 Primary Tabs matching TopNavigation.tsx
      const wchar_t* names[UI_TAB_COUNT] = {
          L"Home", L"Library", L"Steam", L"Tools", L"Settings"};
      for (int i = 0; i < UI_TAB_COUNT; ++i) {
        const float tx = nl.nav_x + inset + i * pill_w;
        const bool active = (target_tab == i);
        const bool hov = !active && ptr_in(tx, nl.nav_y, pill_w, nl.nav_h);
        if (hov) {
          fill_rrect(tx + sc(2.0f), nl.nav_y + inset, pill_w - sc(4.0f),
                     nl.nav_h - 2.0f * inset, (nl.nav_h - 2.0f * inset) * 0.5f,
                     g_br_pill_bg);
        }
        float mag = motion::enabled(motion::dock)
                        ? 1 + .095f * std::max(hov ? 1.f : 0.f,
                                               1 - std::min(1.f, std::abs(g_nav_pill_pos - i)))
                        : 1.f;
        motion_transform magnify(
            D2D1::Matrix3x2F::Scale(mag, mag, {tx + pill_w * .5f, nl.nav_y + nl.nav_h * .5f}));
        text_out(g_f_nav, tx, nl.nav_y, pill_w, nl.nav_h, names[i],
                 active ? g_br_ink : (hov ? g_br_white : g_br_sub),
                 DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        // Thin vertical divider between inactive tabs
        if (i < UI_TAB_COUNT - 1 && !active && target_tab != i + 1) {
          const float dx = tx + pill_w;
          g_ctx->DrawLine({dx, nl.nav_y + sy(18.0f)}, {dx, nl.nav_y + nl.nav_h - sy(18.0f)},
                          g_br_border, sc(1.0f));
        }
      }
    }
  }

  // Group 2: Right Status Island drops smoothly with slight parallax stagger
  {
    const float island_cx = nl.island_x + nl.island_w * 0.5f;
    const float island_cy = nl.island_y + nl.island_h * 0.5f;
    anim_scope stat_a(g_intro_t, 0.08f, 0.46f, 0.0f, -sy(12.0f), 0.96f,
                      island_cx, island_cy);
    if (stat_a.visible) {
      draw_surface(nl.island_x, nl.island_y, nl.island_w, nl.island_h, 10.0f);

      // 1. Clock block (left-aligned stack at island left padding)
      text_out_line(g_f_nav, nl.clock_x, nl.island_y + sy(5.0f), nl.clock_w, sy(25.0f),
                    nl.time_buf, g_br_white, DWRITE_TEXT_ALIGNMENT_LEADING);
      text_out_line(g_f_small, nl.clock_x, nl.island_y + sy(29.0f), nl.clock_w, sy(22.0f),
                    nl.date_buf, g_br_dim, DWRITE_TEXT_ALIGNMENT_LEADING);

      // The middle cells switch to the download or guest status when needed.
      if (nl.ctx_w >= sx(28.0f)) {
        draw_status_divider(nl.div_x, nl);
        g_ctx->PushAxisAlignedClip(
            D2D1::RectF(nl.ctx_x, nl.island_y, nl.ctx_x + nl.ctx_w,
                        nl.island_y + nl.island_h),
            D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

        if (nl.ctx.kind == island_ctx_kind::none) {
          draw_dashboard_metrics(nl);
        } else if (nl.ctx.kind == island_ctx_kind::steam_download) {
          // Top line: mini download arrow glyph + truncated game title
          const float top_y = nl.island_y + sy(7.0f);
          const float arrow_cx = nl.ctx_x + sc(5.5f);
          const float arrow_cy = top_y + sy(9.5f);
          const float stem_h = sc(6.5f);
          g_ctx->DrawLine({arrow_cx, arrow_cy - stem_h * 0.5f},
                          {arrow_cx, arrow_cy + stem_h * 0.4f}, g_br_accent, sc(1.7f));
          g_ctx->DrawLine({arrow_cx - sc(3.2f), arrow_cy + sc(0.2f)},
                          {arrow_cx, arrow_cy + stem_h * 0.5f}, g_br_accent, sc(1.7f));
          g_ctx->DrawLine({arrow_cx + sc(3.2f), arrow_cy + sc(0.2f)},
                          {arrow_cx, arrow_cy + stem_h * 0.5f}, g_br_accent, sc(1.7f));
          g_ctx->DrawLine({arrow_cx - sc(3.8f), arrow_cy + stem_h * 0.72f},
                          {arrow_cx + sc(3.8f), arrow_cy + stem_h * 0.72f},
                          g_br_accent, sc(1.5f));

          const float name_x = nl.ctx_x + sc(11.0f) + sx(6.0f);
          const float name_w = std::max(0.0f, nl.ctx_x + nl.ctx_w - name_x);
          text_out_line(g_f_small, name_x, top_y, name_w, sy(20.0f),
                        nl.ctx.label.c_str(), g_br_white,
                        DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

          // Bottom line: mini progress track + percent
          float pct_needed = measure_text_width(g_f_small, nl.ctx.pct_buf);
          if (pct_needed <= 0.0f) pct_needed = (float)wcslen(nl.ctx.pct_buf) * sc(8.0f);
          pct_needed = std::ceil(pct_needed) + sc(2.0f);

          const float bot_y = nl.island_y + sy(31.0f);
          const float pct_gap = sx(6.0f);
          const float trk_w =
              std::clamp(nl.ctx_w - pct_gap - pct_needed, sx(20.0f), sx(74.0f));
          const float trk_h = sy(5.0f);
          const float trk_y = bot_y + (sy(18.0f) - trk_h) * 0.5f;
          fill_rrect(nl.ctx_x, trk_y, trk_w, trk_h, trk_h * 0.5f, g_br_pill_bg);
          if (!nl.ctx.queued) {
            const float fill_w =
                std::max(trk_h, trk_w * std::clamp(nl.ctx.progress, 0.0f, 1.0f));
            fill_rrect(nl.ctx_x, trk_y, fill_w, trk_h, trk_h * 0.5f, g_br_accent);
          }

          const float pct_x = nl.ctx_x + trk_w + pct_gap;
          const float pct_w = std::max(0.0f, nl.ctx_x + nl.ctx_w - pct_x);
          text_out_line(g_f_small, pct_x, bot_y, pct_w, sy(18.0f),
                        nl.ctx.pct_buf, g_br_dim,
                        DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        } else if (nl.ctx.kind == island_ctx_kind::guest_running) {
          // Accent dot + truncated running game name
          const float dot_r = sc(4.0f);
          D2D1_ELLIPSE dot{{nl.ctx_x + dot_r, nl.island_y + nl.island_h * 0.5f},
                           dot_r, dot_r};
          g_ctx->FillEllipse(&dot, g_br_accent);

          const float name_x = nl.ctx_x + dot_r * 2.0f + sx(8.0f);
          const float name_w = std::max(0.0f, nl.ctx_x + nl.ctx_w - name_x);
          text_out_line(g_f_small, name_x, nl.island_y, name_w, nl.island_h,
                        nl.ctx.label.c_str(), g_br_white,
                        DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }

        g_ctx->PopAxisAlignedClip();
      }

      // 3. Wi-Fi icon (same size/state logic)
      draw_wifi_icon(nl.wifi_cx, nl.wifi_cy, nl.wifi_size, !g_transfer_url.empty());

      stroke_rrect(nl.av_x, nl.av_y, nl.av_sz, nl.av_sz, sc(8.0f), g_br_border_hi, sc(1.0f));
      if (g_logo_bmp) {
        const float inset = sc(3.0f);
        const auto dst = D2D1::RectF(nl.av_x + inset, nl.av_y + inset,
                                    nl.av_x + nl.av_sz - inset, nl.av_y + nl.av_sz - inset);
        g_ctx->DrawBitmap(g_logo_bmp, &dst, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR);
      }

    }
  }
}

// Bottom adaptive controller hint strip (ONLY drawn when controller active!)
void draw_controller_footer(const std::vector<std::pair<wchar_t, const wchar_t*>>& hints) {
  if (!g_controller_active || hints.empty()) return;
  const float bar_h = sy(34.0f);
  const float y = g_h - bar_h - sy(10.0f);
  float x = sx(44.0f);
  for (const auto& h : hints) {
    ID2D1SolidColorBrush* br = g_br_accent;
    bool dark = true;
    if (h.first == L'A') { br = g_br_xbox_a; dark = true; }
    else if (h.first == L'B') { br = g_br_xbox_b; dark = false; }
    else if (h.first == L'X') { br = g_br_xbox_x; dark = false; }
    else if (h.first == L'Y') { br = g_br_xbox_y; dark = true; }
    draw_xbox_btn(x + sc(12.0f), y + bar_h * 0.5f, sc(11.0f), h.first, br, dark);
    text_out(g_f_small, x + sc(28.0f), y, sx(190.0f), bar_h, h.second, g_br_sub,
             DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    x += sx(210.0f);
  }
}

// ============================================================================
// SCREEN 1: HOME (Exact App.tsx + IMG_4524 layout with REAL installed games)
// ============================================================================
D2D1_RECT_F last_art{}, leaving_art{}, entering_art{};
bool morphing_art = false;
std::string moving_art_key;
void track_hero_art(const std::string& key, float x, float y, float w, float h) {
  if (motion::session.editing)
    return;
  last_art = {x, y, x + w, y + h};
  if (morphing_art && key == moving_art_key)
    entering_art = last_art;
}
void draw_shared_art() {
  if (!morphing_art || !motion::enabled(motion::morph) || entering_art.right <= entering_art.left)
    return;
  float u = std::clamp(tab_morph.pos, 0.f, 1.f);
  if (u > .995f) {
    morphing_art = false;
    return;
  }
  auto mix = [&](float a, float b) { return a + (b - a) * u; };
  D2D1_RECT_F r{mix(leaving_art.left, entering_art.left), mix(leaving_art.top, entering_art.top),
                mix(leaving_art.right, entering_art.right),
                mix(leaving_art.bottom, entering_art.bottom)};
  auto* bmp = get_hero_bitmap(moving_art_key);
  if (!bmp)
    bmp = get_cover_bitmap(moving_art_key);
  if (bmp)
    draw_clipped_cover(bmp, r.left, r.top, r.right - r.left, r.bottom - r.top, sc(22), 1 - u * u);
}
// The will-it-boot badge: one glass pill in the shelf's own language (the same
// rounded pill + hairline stroke the hero and inspector use), tinted by state.
// Warn-only: it never blocks Play.
float verdict_badge_width(float h) {
  (void)h;  // Height only sets the pill's radius; width follows the words.
  if (g_verdict_line.empty() || !g_f_small) return 0.0f;
  const float dot = sc(9.0f);
  const float text_w = measure_text_width(g_f_small, g_verdict_line.c_str());
  return std::clamp(sx(16.0f) + dot + sx(9.0f) + text_w + sx(16.0f), sx(132.0f),
                    sx(600.0f));
}

void draw_verdict_badge(float x, float y, float h) {
  const float w = verdict_badge_width(h);
  if (!g_ctx || w <= 0.0f || h <= 2.0f) return;
  // `owned` is the only brush this function creates; it is released once at the
  // end. The shelf's shared brushes are borrowed and must not be released here.
  ID2D1SolidColorBrush* owned = nullptr;
  ID2D1Brush* ink = g_br_sub;
  switch (g_verdict_state) {
    case launch_verdict_state::may_not_boot:
      // The failure card's danger red, so both halves of a verdict read alike.
      if (SUCCEEDED(g_ctx->CreateSolidColorBrush(
              D2D1::ColorF(0.898f, 0.282f, 0.302f, 1.0f), &owned)) &&
          owned)
        ink = owned;
      break;
    case launch_verdict_state::should_boot:
      if (g_br_accent) ink = g_br_accent;
      break;
    case launch_verdict_state::unknown:
    default:
      break;
  }
  if (!ink) return;
  const float dot = sc(9.0f);
  const float text_x = x + sx(16.0f) + dot + sx(9.0f);
  fill_rrect(x, y, w, h, h * 0.5f, g_br_glass2);
  stroke_rrect(x, y, w, h, h * 0.5f, ink, sc(1.1f));
  fill_rrect(x + sx(16.0f), y + (h - dot) * 0.5f, dot, dot, dot * 0.5f, ink);
  text_out_line(g_f_small, text_x, y, w - (text_x - x) - sx(14.0f), h,
                g_verdict_line.c_str(), ink, DWRITE_TEXT_ALIGNMENT_LEADING,
                DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  if (owned) owned->Release();
}

void draw_home_screen() {
  const home_columns cols = get_home_columns();
  const float pad_x = cols.pad_x;
  const float top_y = sy(108.0f);
  const float gap = cols.gap;
  const float full_w = cols.full_w;

  // Upper 9/12 Hero Spotlight + 3/12 Right Stat Cards
  const float hero_w = cols.hero_w;
  const float hero_h = sy(368.0f);
  const float right_x = cols.right_x;
  const float right_w = cols.right_w;

  const bool has_game =
      !g_games.empty() && g_selected >= 0 && g_selected < (int)g_games.size();
  const ui_game* cur = has_game ? &g_games[g_selected] : nullptr;

  const float anim_clk = std::min(g_intro_t, g_tab_t);

  // --- HERO SPOTLIGHT CARD (1920px HD Key Art, Bright Vivid Exposure) ---
  const float hero_rad = sc(12.0f);
  {
    anim_scope hero_a(anim_clk, 0.06f, 0.52f, 0.0f, sy(28.0f), 0.965f,
                      pad_x + hero_w * 0.5f, top_y + hero_h * 0.5f);
    if (hero_a.visible) {
      fill_rrect(pad_x, top_y, hero_w, hero_h, hero_rad, g_br_glass);

      if (cur) {
        const float xf = ease_out_quart(std::clamp(g_hero_xfade_t, 0.0f, 1.0f));
        if (xf < 0.999f && !g_hero_prev_key.empty() &&
            g_hero_prev_key != cur->key_utf8) {
          ID2D1Bitmap* prev_bmp = get_hero_bitmap(g_hero_prev_key);
          if (!prev_bmp) prev_bmp = get_cover_bitmap(g_hero_prev_key);
          if (prev_bmp) {
            draw_clipped_cover(prev_bmp, pad_x, top_y, hero_w, hero_h, hero_rad,
                               1.0f);
          }
        }
        ID2D1Bitmap* hero_bmp = get_hero_bitmap(cur->key_utf8);
        if (!hero_bmp) hero_bmp = get_cover_bitmap(cur->key_utf8);
        if (hero_bmp) {
          track_hero_art(cur->key_utf8, pad_x, top_y, hero_w, hero_h);
          // Full-brightness 100% HD widescreen artwork with smooth crossfade
          draw_clipped_cover(hero_bmp, pad_x, top_y, hero_w, hero_h, hero_rad,
                             xf);
        }
        // Focused editorial scrim on the left side ONLY so right 60% of artwork
        // shines bright, vibrant, and unmuted while title text stays razor-crisp.
        ID2D1RoundedRectangleGeometry* hgeom = nullptr;
        D2D1_ROUNDED_RECT hrr{{pad_x, top_y, pad_x + hero_w, top_y + hero_h},
                              hero_rad, hero_rad};
        if (g_factory &&
            SUCCEEDED(g_factory->CreateRoundedRectangleGeometry(&hrr, &hgeom))) {
          D2D1_LAYER_PARAMETERS1 hlp = D2D1::LayerParameters1(
              D2D1::RectF(pad_x, top_y, pad_x + hero_w, top_y + hero_h), hgeom,
              D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
          g_ctx->PushLayer(hlp, nullptr);

          D2D1_GRADIENT_STOP scrim[4] = {
              {0.00f, D2D1::ColorF(0.055f, 0.057f, 0.062f, 0.76f)},
              {0.26f, D2D1::ColorF(0.055f, 0.057f, 0.062f, 0.44f)},
              {0.50f, D2D1::ColorF(0.055f, 0.057f, 0.062f, 0.08f)},
              {0.72f, D2D1::ColorF(0.055f, 0.057f, 0.062f, 0.00f)}};
          ID2D1GradientStopCollection* gsc = nullptr;
          if (SUCCEEDED(g_ctx->CreateGradientStopCollection(scrim, 4, &gsc))) {
            ID2D1LinearGradientBrush* lgb = nullptr;
            if (SUCCEEDED(g_ctx->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(
                        {pad_x, top_y}, {pad_x + hero_w, top_y}),
                    gsc, &lgb))) {
              g_ctx->FillRectangle(
                  D2D1::RectF(pad_x, top_y, pad_x + hero_w, top_y + hero_h), lgb);
              lgb->Release();
            }
            gsc->Release();
          }
          // Subtle neutral matte-black bottom anchor strip behind the action buttons
          D2D1_GRADIENT_STOP bscrim[2] = {
              {0.0f, D2D1::ColorF(0.052f, 0.054f, 0.058f, 0.00f)},
              {1.0f, D2D1::ColorF(0.052f, 0.054f, 0.058f, 0.42f)}};
          ID2D1GradientStopCollection* bgsc = nullptr;
          if (SUCCEEDED(g_ctx->CreateGradientStopCollection(bscrim, 2, &bgsc))) {
            ID2D1LinearGradientBrush* blgb = nullptr;
            if (SUCCEEDED(g_ctx->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(
                        {pad_x, top_y + hero_h * 0.70f}, {pad_x, top_y + hero_h}),
                    bgsc, &blgb))) {
              g_ctx->FillRectangle(
                  D2D1::RectF(pad_x, top_y + hero_h * 0.70f, pad_x + hero_w,
                              top_y + hero_h),
                  blgb);
              blgb->Release();
            }
            bgsc->Release();
          }
          g_ctx->PopLayer();
          hgeom->Release();
        }
      }
      draw_top_specular_rim(pad_x, top_y, hero_w, hero_rad, 0.36f);
      stroke_rrect(pad_x, top_y, hero_w, hero_h, hero_rad, g_br_border_hi, sc(1.3f));

      // Layered parallax foreground elements cascade cleanly inside the Hero card
      const float hp_x = pad_x + sx(32.0f);
      const float hp_y = top_y + sy(26.0f);
      {
        anim_scope fg_a(anim_clk, 0.16f, 0.44f, -sx(14.0f), sy(14.0f), 1.0f);
        if (fg_a.visible) {
          std::wstring pill_txt = L"▶  Ready";
          if (cur && !cur->engine_type.empty()) pill_txt = L"▶  " + cur->engine_type;
          const float pill_tw = measure_text_width(g_f_small, pill_txt.c_str());
          const float hp_w = std::clamp(pill_tw + sx(36.0f), sx(124.0f), hero_w * 0.44f);
          fill_rrect(hp_x, hp_y, hp_w, sy(36.0f), sy(18.0f), g_br_glass2);
          stroke_rrect(hp_x, hp_y, hp_w, sy(36.0f), sy(18.0f), g_br_border_hi, sc(1.1f));
          text_out_line(g_f_small, hp_x + sx(16.0f), hp_y, hp_w - sx(32.0f), sy(36.0f),
                        pill_txt.c_str(), g_br_white, DWRITE_TEXT_ALIGNMENT_CENTER,
                        DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

          const float title_max_w = hero_w * 0.58f;
          if (cur) {
            const float hero_tw = measure_text_width(g_f_hero, cur->name.c_str());
            IDWriteTextFormat* title_fmt =
                (hero_tw > title_max_w && g_f_hero_md) ? g_f_hero_md : g_f_hero;
            text_out_line(title_fmt, hp_x, top_y + sy(108.0f), title_max_w, sy(74.0f),
                          cur->name.c_str(), g_br_white, DWRITE_TEXT_ALIGNMENT_LEADING,
                          DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
            std::wstring sub = cur->exe;
            if (!cur->meta.empty()) sub += L"  ·  Input: " + cur->meta;
            text_out_line(g_f_body, hp_x, top_y + sy(192.0f), title_max_w, sy(30.0f),
                          sub.c_str(), g_br_sub, DWRITE_TEXT_ALIGNMENT_LEADING,
                          DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
            // Will it boot? The verdict the launch preflight already stored.
            draw_verdict_badge(hp_x, top_y + sy(232.0f), sy(30.0f));
            // The reason, in plain words, under the badge. Empty when there
            // is nothing to explain (unknown / should boot without evidence).
            if (!g_verdict_reason.empty())
              text_out_line(g_f_small, hp_x,
                            top_y + sy(232.0f) + sy(30.0f) + sy(8.0f),
                            title_max_w, sy(24.0f), g_verdict_reason.c_str(),
                            g_br_sub);
          } else {
            text_out_line(g_f_hero, hp_x, top_y + sy(108.0f), hero_w * 0.72f, sy(74.0f),
                          L"Tiramisu", g_br_white, DWRITE_TEXT_ALIGNMENT_LEADING,
                          DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
            text_out(g_f_body, hp_x, top_y + sy(194.0f), hero_w * 0.72f, sy(50.0f),
                     L"No games installed yet — Open Tools to transfer via QR / LAN, or open Steam.",
                     g_br_sub);
          }
        }
      }

      // Hero Bottom-Left Action Row: Play Pill + Circular Exe + Circular Tools
      {
        const float act_y = top_y + hero_h - sy(78.0f);
        const float play_w = sx(184.0f);
        const float play_h = sy(50.0f);
        anim_scope act_a(anim_clk, 0.22f, 0.42f, 0.0f, sy(18.0f), 0.96f,
                         hp_x + play_w * 0.5f, act_y + play_h * 0.5f);
        if (act_a.visible) {
          {
            float mx = 0, my = 0;
            if (motion::enabled(motion::magnetic) &&
                (g_controller_active || ptr_in(hp_x, act_y, play_w, play_h))) {
              mx = g_controller_active ? sx(2.f) : .07f * (g_ptr_x - hp_x - play_w * .5f);
              my = g_controller_active ? -sy(1.5f) : .09f * (g_ptr_y - act_y - play_h * .5f);
            }
            motion_transform magnet(D2D1::Matrix3x2F::Translation(mx, my));
            draw_primary_control(hp_x, act_y, play_w, play_h);
            if (g_controller_active) {
              draw_xbox_btn(hp_x + sx(28.0f), act_y + play_h * 0.5f, sc(12.0f), L'A', g_br_xbox_a,
                            true);
              text_out(g_f_nav, hp_x + sx(46.0f), act_y, play_w - sx(54.0f), play_h,
                       has_game ? L"▶  Play" : L"Transfer", g_br_ink, DWRITE_TEXT_ALIGNMENT_CENTER,
                       DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            } else {
              text_out(g_f_nav, hp_x, act_y, play_w, play_h,
                       has_game ? L"▶  Play" : L"Open Transfer", g_br_ink,
                       DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            }
          }
          const float cbtn_sz = play_h;
          const float c1_x = hp_x + play_w + sx(16.0f);
          fill_rrect(c1_x, act_y, cbtn_sz, cbtn_sz, cbtn_sz * 0.5f, g_br_glass2);
          stroke_rrect(c1_x, act_y, cbtn_sz, cbtn_sz, cbtn_sz * 0.5f, g_br_border_hi, sc(1.1f));
          text_out(g_f_h2, c1_x, act_y, cbtn_sz, cbtn_sz, L"≡", g_br_white,
                   DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
          if (g_controller_active) {
            draw_xbox_btn(c1_x + cbtn_sz - sc(4.0f), act_y + sc(4.0f), sc(10.0f), L'X',
                          g_br_xbox_x, false);
          }

          const float c2_x = c1_x + cbtn_sz + sx(14.0f);
          fill_rrect(c2_x, act_y, cbtn_sz, cbtn_sz, cbtn_sz * 0.5f, g_br_glass2);
          stroke_rrect(c2_x, act_y, cbtn_sz, cbtn_sz, cbtn_sz * 0.5f, g_br_border_hi, sc(1.1f));
          text_out(g_f_h2, c2_x, act_y, cbtn_sz, cbtn_sz, L"⚙", g_br_white,
                   DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
          if (g_controller_active) {
            draw_xbox_btn(c2_x + cbtn_sz - sc(4.0f), act_y + sc(4.0f), sc(10.0f), L'Y',
                          g_br_xbox_y, true);
          }
        }
      }

      // Hero Bottom-Right Carousel Dots (real game count, max 6 dots)
      const int dot_n = std::max(1, std::min(6, (int)g_games.size()));
      float dot_x = pad_x + hero_w - sx(30.0f);
      const float dot_y = top_y + hero_h - sy(36.0f);
      for (int i = dot_n - 1; i >= 0; --i) {
        const bool active_dot = (i == (g_selected % dot_n));
        const float dw = active_dot ? sx(28.0f) : sx(9.0f);
        const float dh = sy(8.0f);
        dot_x -= dw;
        fill_rrect(dot_x, dot_y, dw, dh, dh * 0.5f,
                   active_dot ? g_br_white : g_br_border_hi);
        dot_x -= sx(8.0f);
      }
    }
  }

  // --- RIGHT STACKED GLASS STAT CARDS (Glide smoothly in from right) ---
  const float card_h = (hero_h - gap) * 0.5f;

  // Top Card: Library (REAL installed game count + animated growing pill bars)
  {
    anim_scope lib_a(anim_clk, 0.14f, 0.48f, sx(44.0f), sy(10.0f), 0.96f,
                     right_x + right_w * 0.5f, top_y + card_h * 0.5f);
    if (lib_a.visible) {
      draw_surface(right_x, top_y, right_w, card_h, 24.0f, false);
      text_out(g_f_nav, right_x + sx(22.0f), top_y + sy(18.0f), right_w - sx(60.0f),
               sy(28.0f), L"◫  Library", g_br_white);
      text_out(g_f_nav, right_x + right_w - sx(34.0f), top_y + sy(18.0f), sx(20.0f),
               sy(28.0f), L"›", g_br_dim, DWRITE_TEXT_ALIGNMENT_TRAILING);

      wchar_t cnt_buf[32];
      if (motion::enabled(motion::count_up)) {
        stat_count.step(float(g_games.size()), motion::delta, motion::session.current());
        swprintf(cnt_buf, 32, L"%d",
                 std::clamp(int(std::round(stat_count.pos)), 0, int(g_games.size())));
      } else
        swprintf(cnt_buf, 32, L"%zu", g_games.size());
      text_out(g_f_stat, right_x + sx(22.0f), top_y + sy(66.0f), sx(120.0f),
               sy(56.0f), cnt_buf, g_br_white);
      text_out(g_f_small, right_x + sx(22.0f), top_y + sy(124.0f), sx(120.0f),
               sy(24.0f), g_games.size() == 1 ? L"Game" : L"Games", g_br_dim);

      static const float kBars[7] = {0.24f, 0.34f, 0.48f, 0.56f, 0.86f, 0.62f, 0.68f};
      const float bars_max_h = sy(74.0f);
      const float bars_base_y = top_y + card_h - sy(22.0f);
      const float bar_w = sx(8.0f);
      const float bar_gap = sx(9.0f);
      const float bars_start_x =
          right_x + right_w - sx(24.0f) - (7 * bar_w + 6 * bar_gap);
      for (int i = 0; i < 7; ++i) {
        const float bp = ease_out_quart(
            std::clamp((anim_clk - (0.24f + i * 0.035f)) / 0.36f, 0.0f, 1.0f));
        const float bh = std::max(bar_w, bars_max_h * kBars[i] * bp);
        const float bx = bars_start_x + i * (bar_w + bar_gap);
        const bool hi = (i >= 2 && i <= 4);
        fill_rrect(bx, bars_base_y - bh, bar_w, bh, bar_w * 0.5f,
                   hi ? g_br_white : g_br_border_hi);
      }
    }
  }

  // Bottom Card: Storage (REAL Xbox LocalState disk usage + animated sweeping bar)
  const float st_y = top_y + card_h + gap;
  {
    anim_scope sto_a(anim_clk, 0.22f, 0.48f, sx(50.0f), sy(16.0f), 0.96f,
                     right_x + right_w * 0.5f, st_y + card_h * 0.5f);
    if (sto_a.visible) {
      draw_surface(right_x, st_y, right_w, card_h, 24.0f, false);
      text_out(g_f_nav, right_x + sx(22.0f), st_y + sy(18.0f), right_w - sx(60.0f),
               sy(28.0f), L"▤  Storage", g_br_white);
      text_out(g_f_nav, right_x + right_w - sx(34.0f), st_y + sy(18.0f), sx(20.0f),
               sy(28.0f), L"›", g_br_dim, DWRITE_TEXT_ALIGNMENT_TRAILING);

      wchar_t st_buf[64];
      float pct = 0.0f;
      if (g_storage_total_gb > 0.1) {
        pct = (float)std::clamp(g_storage_used_gb / g_storage_total_gb, 0.0, 1.0);
        if (g_storage_total_gb >= 900.0) {
          swprintf(st_buf, 64, L"%.1f GB / %.1f TB", g_storage_used_gb,
                   g_storage_total_gb / 1000.0);
        } else {
          swprintf(st_buf, 64, L"%.1f GB / %.0f GB", g_storage_used_gb,
                   g_storage_total_gb);
        }
      } else {
        swprintf(st_buf, 64, L"Storage usage unavailable");
      }
      text_out(g_f_nav, right_x + sx(22.0f), st_y + sy(60.0f), right_w - sx(44.0f),
               sy(28.0f), st_buf, g_br_white);
      const std::wstring usb_line =
          g_usb_volumes.empty()
              ? std::wstring(L"USB: Ready (NTFS / exFAT)")
              : (L"USB: " + g_usb_volumes[0]);
      text_out_line(g_f_small, right_x + sx(22.0f), st_y + sy(92.0f),
                    right_w - sx(44.0f), sy(22.0f), usb_line.c_str(),
                    g_usb_volumes.empty() ? g_br_dim : g_br_accent);

      const float trk_x = right_x + sx(22.0f);
      const float trk_y = st_y + card_h - sy(42.0f);
      const float trk_w = right_w - sx(44.0f);
      const float trk_h = sy(22.0f);
      const float fill_p =
          ease_out_quart(std::clamp((anim_clk - 0.34f) / 0.50f, 0.0f, 1.0f));
      fill_rrect(trk_x, trk_y, trk_w, trk_h, trk_h * 0.5f, g_br_pill_bg);
      if (pct > 0.0f && fill_p > 0.0f) {
        const float width = (trk_w - sc(4.0f)) * pct * fill_p;
        fill_rrect(trk_x + sc(2.0f), trk_y + sc(2.0f), width,
                   trk_h - sc(4.0f), std::min(width, trk_h - sc(4.0f)) * 0.5f, g_br_white);
      }
    }
  }

  // --- BOTTOM ROW: CONTINUE PLAYING (Header slides in, cards cascade up!) ---
  const float row_hdr_y = top_y + hero_h + sy(22.0f);
  {
    anim_scope hdr_a(anim_clk, 0.25f, 0.40f, -sx(20.0f), sy(8.0f));
    if (hdr_a.visible) {
      motion_heading(pad_x + sx(4), row_hdr_y, sx(320), sy(32), L"🔖  Continue Playing");

      if (!g_transfer_url.empty()) {
        std::wstring lan_hint = L"LAN Transfer: " + g_transfer_url;
        if (g_upload_total > 0 && g_upload_done < g_upload_total) {
          int upct = (int)((double)g_upload_done * 100.0 / (double)g_upload_total);
          wchar_t ub[128];
          swprintf(ub, 128, L"Uploading %d%%  ·  %s", upct, g_upload_label.c_str());
          lan_hint = ub;
        }
        text_out(g_f_small, pad_x + full_w - sx(460.0f), row_hdr_y + sy(5.0f),
                 sx(456.0f), sy(26.0f), lan_hint.c_str(), g_br_accent,
                 DWRITE_TEXT_ALIGNMENT_TRAILING);
      }
    }
  }

  const float cards_y = row_hdr_y + sy(42.0f);
  // 4 wide-cinema cards (~1.93:1) so Steam cover art & logos fit edge-to-edge
  // without slicing off the left/right letters of game titles!
  const int max_cards = 4;
  const float card_gap = sx(18.0f);
  const float card_w = (full_w - (float)(max_cards - 1) * card_gap) / (float)max_cards;
  const float card_h2 = sy(168.0f);

  if (g_games.empty()) {
    anim_scope ec_a(anim_clk, 0.28f, 0.45f, 0.0f, sy(36.0f), 0.96f,
                    pad_x + full_w * 0.5f, cards_y + card_h2 * 0.5f);
    if (ec_a.visible) {
      draw_surface(pad_x, cards_y, full_w, card_h2, 22.0f, false);
      text_out_line(g_f_h2, pad_x + sx(24.0f), cards_y + sy(44.0f), full_w - sx(48.0f),
                    sy(36.0f), L"Your installed Xbox games will appear here", g_br_white,
                    DWRITE_TEXT_ALIGNMENT_CENTER);
      text_out_line(g_f_body, pad_x + sx(24.0f), cards_y + sy(88.0f), full_w - sx(48.0f),
                    sy(32.0f),
                    L"Open Tools to scan the QR code and drop a game from your phone/PC, or open Steam to download.",
                    g_br_dim, DWRITE_TEXT_ALIGNMENT_CENTER);
    }
  } else {
    const int total = (int)g_games.size();
    int start = 0;
    if (total > max_cards) {
      start = std::clamp(g_selected - 1, 0, total - max_cards);
    }
    for (int slot = 0; slot < max_cards && (start + slot) < total; ++slot) {
      const int idx = start + slot;
      const auto& gm = g_games[idx];
      const bool sel = (idx == g_selected);
      const bool hov = !sel && ptr_in(pad_x + slot * (card_w + card_gap),
                                      cards_y, card_w, card_h2);
      const float cx = pad_x + slot * (card_w + card_gap);
      const float cy = cards_y - (sel ? sy(5.0f) : (hov ? sy(2.0f) : 0.0f));
      const float rad = sc(20.0f);

      // Sequential left-to-right rising cascade for each game icon/card!
      anim_scope card_a(anim_clk, 0.28f + slot * (motion::enabled(motion::stagger) ? .135f : .09f),
                        0.46f, 0.0f, sy(46.0f), 0.91f, cx + card_w * 0.5f, cy + card_h2 * 0.5f);
      if (!card_a.visible) continue;
      motion_transform artTilt(card_tilt(cx, cy, card_w, card_h2, sel || hov));

      if (sel) {
        ID2D1SolidColorBrush* glow = nullptr;
        g_ctx->CreateSolidColorBrush(D2D1::ColorF(0.90f, 0.87f, 0.86f, 0.22f), &glow);
        if (glow) {
          stroke_rrect(cx - sc(3.0f), cy - sc(3.0f), card_w + sc(6.0f),
                       card_h2 + sc(6.0f), rad + sc(3.0f), glow, sc(4.5f));
          glow->Release();
        }
      }

      draw_surface(cx, cy, card_w, card_h2, 20.0f, sel);
      ID2D1Bitmap* cover = get_cover_bitmap(gm.key_utf8);
      if (cover) {
        draw_clipped_cover(cover, cx, cy, card_w, card_h2, rad, 1.0f, true, sel || hov);
      } else {
        std::wstring mono_ch = gm.name.empty() ? L"T" : gm.name.substr(0, 1);
        text_out_line(g_f_stat, cx, cy + sy(26.0f), card_w, sy(66.0f),
                      mono_ch.c_str(), g_br_accent, DWRITE_TEXT_ALIGNMENT_CENTER);
      }

      text_out_line(g_f_nav, cx + sx(16.0f), cy + card_h2 - sy(40.0f),
                    card_w - sx(32.0f), sy(28.0f), gm.name.c_str(), g_br_white,
                    DWRITE_TEXT_ALIGNMENT_LEADING,
                    DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
      card_light(cx, cy, card_w, card_h2, sel || hov);
      draw_top_specular_rim(cx, cy, card_w, rad, sel ? 0.45f : 0.22f);
      stroke_rrect(cx, cy, card_w, card_h2, rad,
                   sel ? g_br_white : (hov ? g_br_border_hi : g_br_border),
                   sel ? sc(2.6f) : sc(1.2f));
    }
  }

  draw_controller_footer({{L'A', L"Launch Game"},
                          {L'X', L"Switch Exe"},
                          {L'Y', L"Transfer / QR"}});
}

// ============================================================================
// SCREEN 2: LIBRARY (2-Pane Inspector + 4-Column Cover Art Grid)
// ============================================================================
void draw_library_screen() {
  const float pad_x = sx(44.0f);
  const float top_y = sy(108.0f);
  const float full_w = g_w - 2.0f * pad_x;
  const float full_h = g_h - top_y - sy(54.0f);
  const float gap = sx(18.0f);

  const float left_w = full_w * 0.25f;
  const float right_x = pad_x + left_w + gap;
  const float right_w = full_w - left_w - gap;

  // Left Rail: Real Library Summary & Drives
  draw_surface(pad_x, top_y, left_w, full_h, 24.0f);
  text_out(g_f_h2, pad_x + sx(22.0f), top_y + sy(22.0f), left_w - sx(44.0f),
           sy(34.0f), L"Game Library", g_br_white);
  wchar_t sub[64];
  swprintf(sub, 64, L"%zu Installed on Xbox", g_games.size());
  text_out(g_f_small, pad_x + sx(22.0f), top_y + sy(58.0f), left_w - sx(44.0f),
           sy(24.0f), sub, g_br_dim);

  // Library View Filter Pills (All Installed/USB vs USB Downloads)
  wchar_t all_lbl[64];
  swprintf(all_lbl, 64, L"All Titles (%zu)", g_games.size());
  wchar_t usb_lbl[64];
  swprintf(usb_lbl, 64, L"USB / Drives (%zu)", g_usb_items.size());
  const wchar_t* filter_labels[2] = {all_lbl, usb_lbl};
  for (int i = 0; i < 2; ++i) {
    const float fx = pad_x + sx(18.0f);
    const float fy = top_y + sy(96.0f + i * 46.0f);
    const float fw = left_w - sx(36.0f);
    const bool act = (g_lib_filter == i);
    const bool hov = ptr_in(fx, fy, fw, sy(38.0f));
    if (act) {
      draw_primary_control(fx, fy, fw, sy(38.0f));
    } else {
      fill_rrect(fx, fy, fw, sy(38.0f), sy(19.0f), hov ? g_br_glass2 : g_br_pill_bg);
      stroke_rrect(fx, fy, fw, sy(38.0f), sy(19.0f),
                   hov ? g_br_border_hi : g_br_border, sc(1.0f));
    }
    text_out_line(g_f_small, fx + sx(14.0f), fy, fw - sx(28.0f), sy(38.0f),
                  filter_labels[i], act ? g_br_ink : g_br_white,
                  DWRITE_TEXT_ALIGNMENT_LEADING,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  }

  text_out(g_f_small, pad_x + sx(24.0f), top_y + sy(198.0f), left_w - sx(48.0f),
           sy(24.0f), L"Add Games", g_br_accent);
  constexpr const wchar_t* add_actions[] = {
      L"Rescan USB (NTFS / exFAT)",
      L"Pick USB Folder (Xbox)",
      L"Transfer over LAN",
      L"Open Steam library"};
  for (int i = 0; i < 4; ++i) {
    const float x = pad_x + sx(18.0f);
    const float y = top_y + sy(226.0f + i * 44.0f);
    const float w = left_w - sx(36.0f);
    const bool hover = ptr_in(x, y, w, sy(36.0f));
    fill_rrect(x, y, w, sy(36.0f), sy(18.0f), hover ? g_br_glass2 : g_br_pill_bg);
    stroke_rrect(x, y, w, sy(36.0f), sy(18.0f),
                 hover ? g_br_border_hi : g_br_border, sc(1.0f));
    text_out_line(g_f_small, x + sx(14.0f), y, w - sx(28.0f), sy(36.0f),
                  add_actions[i], g_br_white, DWRITE_TEXT_ALIGNMENT_LEADING,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  }
  text_out(g_f_small, pad_x + sx(24.0f), top_y + sy(412.0f), left_w - sx(48.0f),
           sy(22.0f), L"Connected Drives", g_br_accent);
  if (g_usb_volumes.empty()) {
    text_out(g_f_small, pad_x + sx(24.0f), top_y + sy(436.0f), left_w - sx(48.0f),
             sy(72.0f), L"Plug an NTFS or exFAT USB drive or pick a folder above.", g_br_dim);
  } else {
    for (int i = 0; i < 4 && i < (int)g_usb_volumes.size(); ++i) {
      text_out_line(g_f_small, pad_x + sx(24.0f), top_y + sy(438.0f + i * 26.0f),
                    left_w - sx(48.0f), sy(24.0f), g_usb_volumes[i].c_str(), g_br_sub);
    }
  }

  const float insp_h = sy(196.0f);
  const float grid_y = top_y + insp_h + gap;
  const float grid_h = full_h - insp_h - gap;

  if (g_lib_filter == 1) {
    // USB & External Drive Downloads Browser
    draw_surface(right_x, top_y, right_w, insp_h, 24.0f);
    text_out_line(g_f_small, right_x + sx(26.0f), top_y + sy(20.0f), right_w - sx(52.0f),
                  sy(22.0f), L"USB & EXTERNAL STORAGE (NTFS · exFAT · FAT32)",
                  g_br_accent, DWRITE_TEXT_ALIGNMENT_LEADING,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
    const bool has_usb =
        !g_usb_items.empty() && g_usb_selected >= 0 && g_usb_selected < (int)g_usb_items.size();
    const std::wstring htitle =
        has_usb ? g_usb_items[g_usb_selected].name
                : (g_usb_volumes.empty() ? L"No USB Drive Detected"
                                         : L"USB Ready — Place Games / .zip / .iso on Drive");
    text_out_line(g_f_h2, right_x + sx(26.0f), top_y + sy(46.0f), right_w - sx(52.0f),
                  sy(36.0f), htitle.c_str(), g_br_white,
                  DWRITE_TEXT_ALIGNMENT_LEADING,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
    std::wstring hsub;
    if (g_usb_installing) {
      wchar_t pb[128];
      swprintf(pb, 128, L"Installing %d%% · %s", (int)(g_usb_install_pct * 100.0f),
               g_usb_install_label.c_str());
      hsub = pb;
    } else if (has_usb) {
      const auto& ui = g_usb_items[g_usb_selected];
      hsub = ui.drive_badge + L"  ·  " + ui.kind +
             (ui.size_str.empty() ? L"" : (L"  ·  " + ui.size_str)) +
             (ui.installed_internal ? L"  ·  Already Installed on Xbox" : L"  ·  Ready to Download to Xbox SSD");
    } else {
      hsub = L"Supports unpacked game folders, .zip archives, and .iso images on NTFS / exFAT.";
    }
    text_out_line(g_f_mono, right_x + sx(26.0f), top_y + sy(88.0f), right_w - sx(52.0f),
                  sy(24.0f), hsub.c_str(), g_br_sub,
                  DWRITE_TEXT_ALIGNMENT_LEADING,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);

    const float by = top_y + insp_h - sy(58.0f);
    if (has_usb) {
      draw_primary_control(right_x + sx(26.0f), by, sx(236.0f), sy(40.0f));
      if (g_controller_active) {
        draw_xbox_btn(right_x + sx(48.0f), by + sy(20.0f), sc(10.0f), L'A',
                      g_br_xbox_a, true);
      }
      const wchar_t* dlab = g_usb_installing ? L"Installing..."
                          : (g_usb_items[g_usb_selected].installed_internal
                                 ? L"Re-Download to Xbox"
                                 : L"⬇  Download to Xbox");
      text_out_line(g_f_small, right_x + sx(g_controller_active ? 64.0f : 26.0f), by,
                    sx(g_controller_active ? 188.0f : 236.0f), sy(40.0f),
                    dlab, g_br_ink, DWRITE_TEXT_ALIGNMENT_CENTER,
                    DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    fill_rrect(right_x + sx(276.0f), by, sx(176.0f), sy(40.0f), sy(20.0f), g_br_glass2);
    stroke_rrect(right_x + sx(276.0f), by, sx(176.0f), sy(40.0f), sy(20.0f),
                 ptr_in(right_x + sx(276.0f), by, sx(176.0f), sy(40.0f)) ? g_br_white : g_br_border_hi, sc(1.0f));
    text_out_line(g_f_small, right_x + sx(284.0f), by, sx(160.0f), sy(40.0f),
                  L"↻ Rescan Drives", g_br_white, DWRITE_TEXT_ALIGNMENT_CENTER,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    fill_rrect(right_x + sx(466.0f), by, sx(184.0f), sy(40.0f), sy(20.0f), g_br_glass2);
    stroke_rrect(right_x + sx(466.0f), by, sx(184.0f), sy(40.0f), sy(20.0f),
                 ptr_in(right_x + sx(466.0f), by, sx(184.0f), sy(40.0f)) ? g_br_white : g_br_border_hi, sc(1.0f));
    text_out_line(g_f_small, right_x + sx(474.0f), by, sx(168.0f), sy(40.0f),
                  L"Pick USB Folder", g_br_white, DWRITE_TEXT_ALIGNMENT_CENTER,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    if (g_usb_installing) {
      fill_rrect(right_x + sx(26.0f), top_y + sy(118.0f), right_w - sx(52.0f),
                 sy(8.0f), sy(4.0f), g_br_pill_bg);
      fill_rrect(right_x + sx(26.0f), top_y + sy(118.0f),
                 (right_w - sx(52.0f)) * std::clamp(g_usb_install_pct, 0.02f, 1.0f),
                 sy(8.0f), sy(4.0f), g_br_accent);
    }

    draw_surface(right_x, grid_y, right_w, grid_h, 24.0f);
    if (g_usb_items.empty()) {
      text_out_line(g_f_body, right_x + sx(24.0f), grid_y + grid_h * 0.42f,
                    right_w - sx(48.0f), sy(36.0f),
                    L"No USB game folders, .zip archives, or .iso images found yet.",
                    g_br_dim, DWRITE_TEXT_ALIGNMENT_CENTER);
    } else {
      const float rpad = sx(18.0f);
      const float row_h = sy(56.0f);
      const int max_vis = std::max(1, (int)((grid_h - 2.0f * rpad) / row_h));
      const int start = ((int)g_usb_items.size() > max_vis)
                            ? std::clamp(g_usb_selected - max_vis / 2, 0,
                                         (int)g_usb_items.size() - max_vis)
                            : 0;
      for (int i = start; i < (int)g_usb_items.size() && (i - start) < max_vis; ++i) {
        const float rx = right_x + rpad;
        const float ry = grid_y + rpad + (i - start) * row_h;
        const float rw = right_w - 2.0f * rpad;
        const bool sel = (i == g_usb_selected);
        const bool hov = !sel && ptr_in(rx, ry, rw, row_h - sy(6.0f));
        fill_rrect(rx, ry, rw, row_h - sy(6.0f), sc(14.0f),
                   sel ? g_br_glass2 : (hov ? g_br_glass2 : g_br_pill_bg));
        stroke_rrect(rx, ry, rw, row_h - sy(6.0f), sc(14.0f),
                     sel ? g_br_white : g_br_border, sel ? sc(1.8f) : sc(1.0f));
        const auto& ui = g_usb_items[i];
        text_out_line(g_f_body, rx + sx(16.0f), ry + sy(4.0f), rw * 0.56f, sy(24.0f),
                      ui.name.c_str(), g_br_white, DWRITE_TEXT_ALIGNMENT_LEADING,
                      DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        const std::wstring meta = ui.drive_badge + L" · " + ui.kind +
                                  (ui.size_str.empty() ? L"" : (L" · " + ui.size_str));
        text_out_line(g_f_small, rx + sx(16.0f), ry + sy(26.0f), rw * 0.56f, sy(20.0f),
                      meta.c_str(), g_br_dim, DWRITE_TEXT_ALIGNMENT_LEADING,
                      DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        const std::wstring badge =
            ui.installed_internal ? L"Installed on Xbox ✓"
                                  : (sel ? L"Download (A) ⬇" : L"Download to Xbox");
        text_out_line(g_f_small, rx + rw - sx(210.0f), ry, sx(194.0f), row_h - sy(6.0f),
                      badge.c_str(),
                      ui.installed_internal ? g_br_accent : g_br_white,
                      DWRITE_TEXT_ALIGNMENT_TRAILING,
                      DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      }
    }
    draw_controller_footer({{L'A', L"Download to Xbox"},
                            {L'Y', L"Rescan USB"},
                            {L'B', L"Back to Games"}});
    return;
  }

  // Right Top: Selected Game Inspector Banner
  draw_surface(right_x, top_y, right_w, insp_h, 24.0f);
  const bool has_game =
      !g_games.empty() && g_selected >= 0 && g_selected < (int)g_games.size();
  if (has_game) {
    const auto& gm = g_games[g_selected];
    const float xf = ease_out_quart(std::clamp(g_hero_xfade_t, 0.0f, 1.0f));
    if (xf < 0.999f && !g_hero_prev_key.empty() &&
        g_hero_prev_key != gm.key_utf8) {
      ID2D1Bitmap* prev_bmp = get_hero_bitmap(g_hero_prev_key);
      if (!prev_bmp) prev_bmp = get_cover_bitmap(g_hero_prev_key);
      if (prev_bmp) {
        draw_clipped_cover(prev_bmp, right_x, top_y, right_w, insp_h,
                           sc(24.0f), 1.0f);
      }
    }
    ID2D1Bitmap* hero_bmp = get_hero_bitmap(gm.key_utf8);
    if (!hero_bmp) hero_bmp = get_cover_bitmap(gm.key_utf8);
    if (hero_bmp) {
      track_hero_art(gm.key_utf8, right_x, top_y, right_w, insp_h);
      // Bright HD hero banner art across the Library inspector with smooth crossfade
      draw_clipped_cover(hero_bmp, right_x, top_y, right_w, insp_h, sc(24.0f),
                         xf);
    }
    ID2D1RoundedRectangleGeometry* igeom = nullptr;
    D2D1_ROUNDED_RECT irr{{right_x, top_y, right_x + right_w, top_y + insp_h},
                          sc(24.0f), sc(24.0f)};
    if (g_factory &&
        SUCCEEDED(g_factory->CreateRoundedRectangleGeometry(&irr, &igeom))) {
      D2D1_LAYER_PARAMETERS1 ilp = D2D1::LayerParameters1(
          D2D1::RectF(right_x, top_y, right_x + right_w, top_y + insp_h), igeom,
          D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
      g_ctx->PushLayer(ilp, nullptr);
      D2D1_GRADIENT_STOP scrm[3] = {
          {0.00f, D2D1::ColorF(0.035f, 0.042f, 0.060f, 0.80f)},
          {0.42f, D2D1::ColorF(0.035f, 0.042f, 0.060f, 0.42f)},
          {0.78f, D2D1::ColorF(0.035f, 0.042f, 0.060f, 0.00f)}};
      ID2D1GradientStopCollection* gsc = nullptr;
      if (SUCCEEDED(g_ctx->CreateGradientStopCollection(scrm, 3, &gsc))) {
        ID2D1LinearGradientBrush* lgb = nullptr;
        if (SUCCEEDED(g_ctx->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties({right_x, top_y},
                                                    {right_x + right_w, top_y}),
                gsc, &lgb))) {
          g_ctx->FillRectangle(
              D2D1::RectF(right_x, top_y, right_x + right_w, top_y + insp_h), lgb);
          lgb->Release();
        }
        gsc->Release();
      }
      g_ctx->PopLayer();
      igeom->Release();
    }
    draw_top_specular_rim(right_x, top_y, right_w, sc(24.0f), 0.34f);
    stroke_rrect(right_x, top_y, right_w, insp_h, sc(24.0f), g_br_border_hi, sc(1.2f));

    const std::wstring base_tag =
        gm.is_external
            ? ((gm.source_badge.empty() ? L"USB DRIVE" : gm.source_badge) + L"  ·  " +
               (gm.engine_type.empty() ? L"XBOX DEV MODE READY" : gm.engine_type))
            : (gm.engine_type.empty() ? L"XBOX DEV MODE READY" : gm.engine_type);
    const std::wstring top_tag =
        gm.mod_badge.empty() ? base_tag : (base_tag + L"  ·  " + gm.mod_badge);
    text_out_line(g_f_small, right_x + sx(26.0f), top_y + sy(20.0f), right_w * 0.64f,
                  sy(22.0f), top_tag.c_str(),
                  g_br_accent, DWRITE_TEXT_ALIGNMENT_LEADING,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
    text_out_line(g_f_h2, right_x + sx(26.0f), top_y + sy(46.0f), right_w * 0.58f,
                  sy(36.0f), gm.name.c_str(), g_br_white,
                  DWRITE_TEXT_ALIGNMENT_LEADING,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
    text_out_line(g_f_mono, right_x + sx(26.0f), top_y + sy(88.0f), right_w * 0.58f,
                  sy(24.0f), gm.exe.c_str(), g_br_sub,
                  DWRITE_TEXT_ALIGNMENT_LEADING,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);

    const float by = top_y + insp_h - sy(58.0f);
    draw_primary_control(right_x + sx(26.0f), by, sx(152.0f), sy(40.0f));
    if (g_controller_active) {
      draw_xbox_btn(right_x + sx(50.0f), by + sy(20.0f), sc(10.0f), L'A',
                    g_br_xbox_a, true);
    }
    const wchar_t* play_lbl =
        (!gm.win32_readable && gm.is_external) ? L"⬇  Install" : L"▶  Play";
    text_out(g_f_body, right_x + sx(g_controller_active ? 64.0f : 26.0f), by,
             sx(g_controller_active ? 104.0f : 152.0f), sy(40.0f), play_lbl,
             g_br_ink, DWRITE_TEXT_ALIGNMENT_CENTER,
             DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    fill_rrect(right_x + sx(190.0f), by, sx(168.0f), sy(40.0f), sy(20.0f),
               g_br_glass2);
    stroke_rrect(right_x + sx(190.0f), by, sx(168.0f), sy(40.0f), sy(20.0f),
                 ptr_in(right_x + sx(190.0f), by, sx(168.0f), sy(40.0f))
                     ? g_br_white : g_br_border_hi, sc(1.0f));
    if (g_controller_active) {
      draw_xbox_btn(right_x + sx(212.0f), by + sy(20.0f), sc(10.0f), L'X',
                    g_br_xbox_x, false);
    }
    text_out(g_f_small, right_x + sx(g_controller_active ? 226.0f : 190.0f), by,
             sx(g_controller_active ? 124.0f : 168.0f), sy(40.0f),
             L"Switch Exe", g_br_white, DWRITE_TEXT_ALIGNMENT_CENTER,
             DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    // Per-game Input Mode cycle button (auto / controller / kbm / pad2kbm)
    const float inp_x = right_x + sx(370.0f);
    const float inp_w = sx(184.0f);
    fill_rrect(inp_x, by, inp_w, sy(40.0f), sy(20.0f), g_br_glass2);
    stroke_rrect(inp_x, by, inp_w, sy(40.0f), sy(20.0f),
                 ptr_in(inp_x, by, inp_w, sy(40.0f)) ? g_br_white : g_br_border_hi,
                 sc(1.0f));
    std::wstring inp_lbl = L"Input: " + (gm.meta.empty() ? std::wstring(L"auto") : gm.meta);
    text_out_line(g_f_small, inp_x + sx(10.0f), by, inp_w - sx(20.0f), sy(40.0f),
                  inp_lbl.c_str(), g_br_accent, DWRITE_TEXT_ALIGNMENT_CENTER,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    // Two-step safe Uninstall pill OR Download-to-Xbox pill for USB games
    const float del_x = right_x + sx(566.0f);
    const float del_w = sx(184.0f);
    const bool dhov = ptr_in(del_x, by, del_w, sy(40.0f));
    if (gm.is_external) {
      fill_rrect(del_x, by, del_w, sy(40.0f), sy(20.0f), g_br_glass2);
      stroke_rrect(del_x, by, del_w, sy(40.0f), sy(20.0f),
                   dhov ? g_br_white : g_br_accent, sc(1.2f));
      text_out_line(g_f_small, del_x + sx(10.0f), by, del_w - sx(20.0f), sy(40.0f),
                    g_usb_installing ? L"Installing..." : L"⬇  Save to Xbox",
                    g_br_accent, DWRITE_TEXT_ALIGNMENT_CENTER,
                    DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    } else {
      const bool armed = (g_delete_confirm_idx == g_selected);
      fill_rrect(del_x, by, del_w, sy(40.0f), sy(20.0f),
                 armed ? g_br_xbox_b : g_br_glass2);
      stroke_rrect(del_x, by, del_w, sy(40.0f), sy(20.0f),
                   (armed || dhov) ? g_br_white : g_br_xbox_b, sc(1.2f));
      text_out_line(g_f_small, del_x + sx(10.0f), by, del_w - sx(20.0f), sy(40.0f),
                    armed ? L"Confirm Delete?" : L"Uninstall",
                    armed ? g_br_white : g_br_xbox_b,
                    DWRITE_TEXT_ALIGNMENT_CENTER,
                    DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }

    // Per-game Mod profile / toggle pill
    const float mod_x = right_x + sx(762.0f);
    const float mod_w = sx(188.0f);
    if (mod_x + mod_w <= right_x + right_w - sx(16.0f)) {
      fill_rrect(mod_x, by, mod_w, sy(40.0f), sy(20.0f), g_br_glass2);
      stroke_rrect(mod_x, by, mod_w, sy(40.0f), sy(20.0f),
                   ptr_in(mod_x, by, mod_w, sy(40.0f)) ? g_br_white : g_br_border_hi,
                   sc(1.0f));
      std::wstring mod_lbl = gm.mod_badge.empty() ? L"Mods: default" : gm.mod_badge;
      text_out_line(g_f_small, mod_x + sx(10.0f), by, mod_w - sx(20.0f), sy(40.0f),
                    mod_lbl.c_str(), g_br_accent, DWRITE_TEXT_ALIGNMENT_CENTER,
                    DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }

    // Will it boot? Right-aligned with the action row so the badge reads as
    // part of the inspector, not as another button.
    const float badge_h = sy(40.0f);
    const float badge_w = verdict_badge_width(badge_h);
    if (badge_w > 0.0f)
      draw_verdict_badge(right_x + right_w - sx(26.0f) - badge_w, by, badge_h);
  }

  // Right Bottom: 4-Column Cover Art Grid
  draw_surface(right_x, grid_y, right_w, grid_h, 24.0f);

  const int cols = 4;
  const float gpad = sx(18.0f);
  const float cgap = sx(16.0f);
  const float cw = (right_w - 2.0f * gpad - (cols - 1) * cgap) / (float)cols;
  const float ch = cw / 1.92f;
  const int vis_rows = std::max(1, (int)((grid_h - 2.0f * gpad + cgap) / (ch + cgap)));
  const int sel_row = g_selected / cols;
  const int target_row = std::max(0, sel_row - vis_rows + 1);
  if (motion::enabled(motion::scrolling))
    library_scroll.step(float(target_row), motion::delta, motion::session.current());
  else
    library_scroll = {float(target_row), 0};
  const float scroll =
      std::clamp(library_scroll.pos, 0.f,
                 float(std::max(0, (int(g_games.size()) + cols - 1) / cols - vis_rows)));
  const int start_row = int(scroll);
  g_ctx->PushAxisAlignedClip(
      {right_x + gpad, grid_y + gpad - sc(4), right_x + right_w - gpad, grid_y + grid_h},
      D2D1_ANTIALIAS_MODE_ALIASED);

  for (int i = start_row * cols; i < (int)g_games.size(); ++i) {
    const int r = (i / cols) - start_row;
    const int c = i % cols;
    if (r > vis_rows)
      break;
    const float cx = right_x + gpad + c * (cw + cgap);
    const float cy = grid_y + gpad + ((i / cols) - scroll) * (ch + cgap);
    const bool sel = (i == g_selected);
    const bool hov = !sel && ptr_in(cx, cy, cw, ch);
    const float rad = sc(16.0f);

    const int vis_idx = r * cols + c;
    anim_scope lc_a(g_tab_t, 0.06f + vis_idx * (motion::enabled(motion::stagger) ? .09f : .055f),
                    0.38f, 0.0f, sy(28.0f), 0.93f, cx + cw * 0.5f, cy + ch * 0.5f);
    if (!lc_a.visible) continue;
    motion_transform artTilt(card_tilt(cx, cy, cw, ch, sel || hov));

    draw_surface(cx, cy, cw, ch, 16.0f, sel);
    ID2D1Bitmap* cover = get_cover_bitmap(g_games[i].key_utf8);
    if (cover)
      draw_clipped_cover(cover, cx, cy, cw, ch, rad, 1.0f, true, sel || hov);
    text_out_line(g_f_small, cx + sx(12.0f), cy + ch - sy(30.0f), cw - sx(24.0f),
                  sy(24.0f), g_games[i].name.c_str(), g_br_white,
                  DWRITE_TEXT_ALIGNMENT_LEADING,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
    card_light(cx, cy, cw, ch, sel || hov);
    draw_top_specular_rim(cx, cy, cw, rad, sel ? 0.40f : 0.20f);
    stroke_rrect(cx, cy, cw, ch, rad,
                 sel ? g_br_white : (hov ? g_br_border_hi : g_br_border),
                 sel ? sc(2.4f) : sc(1.1f));
  }

  g_ctx->PopAxisAlignedClip();
  draw_controller_footer({{L'A', L"Play Selected"},
                          {L'X', L"Switch Exe"},
                          {L'Y', L"Rescan Library"},
                          {L'M', L"Mod Profile"},
                          {L'B', L"Back to Home"}});
}

// ============================================================================
// SCREEN 3: STEAM ("Steam's Room" — Navy Sidebar, 2:3 Portrait Grid, Store, Downloads)
// ============================================================================
struct steam_screen_layout {
  float bot_y;
  float sb_x, sb_y, sb_w, sb_h;
  float sb_pad, sb_inner_w;
  float acct_y, acct_h;
  float nav_y0, nav_h, nav_gap;
  float relink_y, signout_y, util_h;
  float cnt_x, cnt_y, cnt_w, cnt_h;
  int lib_cols, lib_vis_rows;
  float lib_gap, lib_row_gap, lib_card_w, lib_card_h, lib_label_h, lib_row_pitch;
  float chip_y, chip_w, chip_h, chip_gap;
  float store_y0, store_row_h, store_row_gap, store_pitch;
  int store_vis_rows;
  float dl_y0, dl_row_h, dl_row_gap, dl_pitch, dl_cancel_w, dl_cancel_h;
  int dl_vis_rows;
  float det_x, det_y, det_w, det_h, det_pad, det_art_h;
  float det_act_x, det_act_y, det_act_w, det_act_h;
  float det_back_x, det_back_y, det_back_w, det_back_h;
  float qr_panel_x, qr_panel_y, qr_panel_w, qr_panel_h;
  float qr_box_x, qr_box_y, qr_box_sz;
  float qr_retry_x, qr_retry_y, qr_retry_w, qr_retry_h;
};

steam_screen_layout get_steam_layout() {
  steam_screen_layout l{};
  l.sb_x = 0.0f;
  l.sb_y = sy(92.0f);
  l.sb_w = sx(308.0f);
  l.sb_h = g_h - l.sb_y;
  l.sb_pad = sx(22.0f);
  l.sb_inner_w = l.sb_w - 2.0f * l.sb_pad;

  l.acct_y = l.sb_y + sy(16.0f);
  l.acct_h = sy(150.0f);
  l.nav_y0 = l.acct_y + l.acct_h + sy(18.0f);
  l.nav_h = sy(48.0f);
  l.nav_gap = sy(8.0f);

  l.bot_y = g_h - (g_controller_active ? sy(48.0f) : sy(20.0f));
  l.util_h = sy(38.0f);
  l.signout_y = l.bot_y - l.util_h;
  l.relink_y = l.signout_y - sy(8.0f) - l.util_h;

  l.cnt_x = l.sb_w + sx(38.0f);
  l.cnt_y = l.sb_y + sy(14.0f);
  l.cnt_w = g_w - l.cnt_x - sx(38.0f);
  l.cnt_h = l.bot_y - l.cnt_y;

  l.lib_cols = 5;
  l.lib_gap = sx(24.0f);
  l.lib_card_w = (l.cnt_w - 4.0f * l.lib_gap) / (float)l.lib_cols;
  l.lib_card_h = l.lib_card_w * 1.5f;  // 2:3 Steam portrait capsule
  l.lib_label_h = sy(26.0f);
  l.lib_row_gap = sy(10.0f);
  l.lib_row_pitch = l.lib_card_h + l.lib_label_h + l.lib_row_gap;
  l.lib_vis_rows = std::max(1, (int)((l.cnt_h + l.lib_row_gap) / l.lib_row_pitch));

  l.chip_y = l.cnt_y;
  l.chip_w = sx(156.0f);
  l.chip_h = sy(36.0f);
  l.chip_gap = sx(12.0f);
  l.store_y0 = l.chip_y + l.chip_h + sy(16.0f);
  l.store_row_h = sy(92.0f);
  l.store_row_gap = sy(10.0f);
  l.store_pitch = l.store_row_h + l.store_row_gap;
  l.store_vis_rows = std::max(
      1, (int)(((l.cnt_y + l.cnt_h) - l.store_y0 + l.store_row_gap) / l.store_pitch));

  l.dl_y0 = l.cnt_y + sy(42.0f);
  l.dl_row_h = sy(92.0f);
  l.dl_row_gap = sy(12.0f);
  l.dl_pitch = l.dl_row_h + l.dl_row_gap;
  l.dl_cancel_w = sx(128.0f);
  l.dl_cancel_h = sy(38.0f);
  l.dl_vis_rows = std::max(
      1, (int)(((l.cnt_y + l.cnt_h) - l.dl_y0 + l.dl_row_gap) / l.dl_pitch));

  l.det_w = g_w * 0.46f;
  l.det_x = g_w - l.det_w - sx(24.0f);
  l.det_y = l.cnt_y;
  l.det_h = l.bot_y - l.det_y;
  l.det_pad = sx(28.0f);
  const float det_inner_w = l.det_w - 2.0f * l.det_pad;
  l.det_art_h = std::min(det_inner_w * (9.0f / 16.0f), sy(252.0f));
  l.det_act_h = sy(44.0f);
  l.det_act_y = l.det_y + l.det_h - sy(64.0f);
  l.det_back_w = sx(120.0f);
  l.det_back_y = l.det_act_y;
  l.det_back_h = l.det_act_h;
  l.det_back_x = l.det_x + l.det_w - l.det_pad - l.det_back_w;
  l.det_act_x = l.det_x + l.det_pad;
  l.det_act_w = std::max(sx(180.0f), l.det_back_x - l.det_act_x - sx(14.0f));

  l.qr_panel_w = sx(440.0f);
  l.qr_panel_h = sy(468.0f);
  l.qr_panel_x = l.cnt_x + (l.cnt_w - l.qr_panel_w) * 0.5f;
  l.qr_panel_y = l.cnt_y + (l.cnt_h - l.qr_panel_h) * 0.5f;
  l.qr_box_sz = sc(236.0f);
  l.qr_box_x = l.qr_panel_x + (l.qr_panel_w - l.qr_box_sz) * 0.5f;
  l.qr_box_y = l.qr_panel_y + sy(92.0f);
  l.qr_retry_w = sx(204.0f);
  l.qr_retry_h = sy(40.0f);
  l.qr_retry_x = l.qr_panel_x + (l.qr_panel_w - l.qr_retry_w) * 0.5f;
  l.qr_retry_y = l.qr_panel_y + l.qr_panel_h - sy(60.0f);
  return l;
}

void draw_steam_scrollbar(float x, float y, float h, int start, int vis, int total) {
  if (total <= vis || vis <= 0 || h <= 20.0f) return;
  const float trk_w = sx(5.0f);
  fill_rrect(x, y, trk_w, h, trk_w * 0.5f, g_br_stm_track);
  const float thumb_h = std::max(sy(28.0f), h * ((float)vis / (float)total));
  const float max_start = (float)std::max(1, total - vis);
  const float thumb_y = y + (h - thumb_h) * ((float)start / max_start);
  fill_rrect(x, thumb_y, trk_w, thumb_h, trk_w * 0.5f, g_br_stm_blue);
}

void queue_steam_item_art(uint32_t app_id, const std::string& title_u8,
                          const std::string& install_dir_u8, bool want_portrait) {
  static std::unordered_set<std::string> s_art_req;
  if (app_id > 0 && app_id != 480) {
    const std::string ckey = "steam_" + std::to_string(app_id);
    if (s_art_req.insert(ckey).second) {
      cover_art_request(ckey, install_dir_u8, app_id);
    }
    if (want_portrait) {
      const std::string pkey = "steam_portrait_" + std::to_string(app_id);
      if (s_art_req.insert(pkey).second) {
        cover_art_request_portrait(pkey, app_id);
      }
    }
  } else if (!title_u8.empty()) {
    if (s_art_req.insert("nonsteam_" + title_u8).second) {
      cover_art_request(title_u8, install_dir_u8, 0);
    }
  }
}

#include "steam_panel.inl"

void draw_steam_screen() {
  const steam_screen_layout l = get_steam_layout();
  const bool qr_active =
      (g_qr_size > 0 && g_qr_text.find("s.team") != std::string::npos);
  static bool s_relink_saw_qr = false;
  if (!g_steam_relink_modal) {
    s_relink_saw_qr = false;
  } else if (qr_active) {
    s_relink_saw_qr = true;
  } else if (s_relink_saw_qr) {
    g_steam_relink_modal = false;
    s_relink_saw_qr = false;
  }

  // Queue cover + portrait art requests for library items
  for (const auto& item : g_steam_library) {
    queue_steam_item_art(item.app_id, wstring_to_utf8(item.title),
                         wstring_to_utf8(item.install_dir), true);
  }

  // 1. LEFT SIDEBAR (full workspace height navy panel, width sx(308))
  g_ctx->FillRectangle(D2D1::RectF(l.sb_x, l.sb_y, l.sb_x + l.sb_w, l.sb_y + l.sb_h),
                       g_br_stm_panel);
  g_ctx->DrawLine({l.sb_x, l.sb_y}, {l.sb_x + l.sb_w, l.sb_y},
                  g_br_stm_border, sc(1.0f));
  g_ctx->DrawLine({l.sb_x + l.sb_w, l.sb_y}, {l.sb_x + l.sb_w, l.sb_y + l.sb_h},
                  g_br_stm_border, sc(1.0f));

  // Account block (~sy(150))
  const float ax = l.sb_x + l.sb_pad;
  if (g_steam_signed_in) {
    const std::wstring persona =
        g_steam_persona.empty() ? L"Steam User" : g_steam_persona;
    const float av_sz = sc(54.0f);
    const float av_y = l.acct_y + sy(16.0f);
    fill_rrect(ax, av_y, av_sz, av_sz, av_sz * 0.5f, g_br_stm_blue_dim);
    stroke_rrect(ax, av_y, av_sz, av_sz, av_sz * 0.5f, g_br_stm_blue_hi, sc(1.6f));
    wchar_t init_ch[2] = {L'S', 0};
    for (wchar_t c : persona) {
      if (!iswspace(c)) {
        init_ch[0] = static_cast<wchar_t>(towupper(c));
        break;
      }
    }
    text_out(g_f_h2, ax, av_y, av_sz, av_sz, init_ch, g_br_stm_white,
             DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    const float tx = ax + av_sz + sx(14.0f);
    const float tw = l.sb_inner_w - av_sz - sx(14.0f);
    text_out_line(g_f_nav, tx, av_y + sy(4.0f), tw, sy(26.0f), persona.c_str(),
                  g_br_stm_white, DWRITE_TEXT_ALIGNMENT_LEADING,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    D2D1_ELLIPSE odot{{tx + sc(5.0f), av_y + sy(40.0f)}, sc(4.5f), sc(4.5f)};
    g_ctx->FillEllipse(&odot, g_br_stm_online);
    text_out_line(g_f_small, tx + sx(15.0f), av_y + sy(29.0f), tw - sx(15.0f),
                  sy(22.0f), g_social_needs_relink ? L"Re-link required" : L"Linked", g_br_stm_gray,
                  DWRITE_TEXT_ALIGNMENT_LEADING,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    const std::wstring games_line =
        std::to_wstring(g_steam_library.size()) + L" games";
    text_out_line(g_f_small, ax, l.acct_y + sy(88.0f), l.sb_inner_w, sy(24.0f),
                  games_line.c_str(), g_br_stm_gray,
                  DWRITE_TEXT_ALIGNMENT_LEADING,
                  DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  } else {
    text_out_line(g_f_h2, ax, l.acct_y + sy(16.0f), l.sb_inner_w, sy(32.0f),
                  L"Steam", g_br_stm_white);
    text_out_line(g_f_body, ax, l.acct_y + sy(54.0f), l.sb_inner_w, sy(24.0f),
                  L"Not signed in", g_br_stm_gray);
    text_out_line(g_f_small, ax, l.acct_y + sy(86.0f), l.sb_inner_w, sy(22.0f),
                  L"Scan QR to link your account", g_br_stm_blue_hi);
  }
  g_ctx->DrawLine({ax, l.acct_y + l.acct_h - sy(6.0f)},
                  {ax + l.sb_inner_w, l.acct_y + l.acct_h - sy(6.0f)},
                  g_br_stm_border, sc(1.0f));

  // Section list: LIBRARY / STORE / DOWNLOADS
  const wchar_t* sec_labels[3] = {L"LIBRARY", L"STORE", L"DOWNLOADS"};
  const int sec_counts[3] = {(int)g_steam_library.size(), -1,
                             (int)g_steam_downloading};
  for (int i = 0; i < 3; ++i) {
    const float ry = l.nav_y0 + i * (l.nav_h + l.nav_gap);
    const bool sel_sec = (static_cast<int>(g_steam_section) == i);
    const bool foc =
        (g_steam_focus == steam_focus_zone::sidebar && g_steam_sidebar_idx == i);
    const bool hov = !sel_sec && ptr_in(ax, ry, l.sb_inner_w, l.nav_h);
    if (sel_sec) {
      fill_rrect(ax, ry, l.sb_inner_w, l.nav_h, sc(10.0f), g_br_stm_blue);
    } else if (hov) {
      fill_rrect(ax, ry, l.sb_inner_w, l.nav_h, sc(10.0f), g_br_stm_blue_dim);
    }
    if (foc) {
      stroke_rrect(ax, ry, l.sb_inner_w, l.nav_h, sc(10.0f),
                   sel_sec ? g_br_stm_white : g_br_stm_blue_hi, sc(2.0f));
    }
    text_out_line(g_f_nav, ax + sx(16.0f), ry, l.sb_inner_w - sx(76.0f), l.nav_h,
                  sec_labels[i],
                  sel_sec ? g_br_stm_white : (hov ? g_br_stm_white : g_br_stm_gray),
                  DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    if (sec_counts[i] >= 0) {
      const std::wstring cstr = std::to_wstring(sec_counts[i]);
      const float bw = std::max(sx(34.0f), measure_text_width(g_f_btn, cstr.c_str()) + sx(18.0f));
      const float bh = sy(24.0f);
      const float bx = ax + l.sb_inner_w - sx(12.0f) - bw;
      const float by = ry + (l.nav_h - bh) * 0.5f;
      fill_rrect(bx, by, bw, bh, bh * 0.5f,
                 sel_sec ? g_br_stm_panel : g_br_stm_blue_dim);
      text_out_line(g_f_btn, bx, by, bw, bh, cstr.c_str(),
                    sel_sec ? g_br_stm_white : g_br_stm_blue_hi,
                    DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
  }

  const wchar_t* action_labels[] = {L"Search", L"Friends", L"Notifications"};
  for (int i = steam_search_row; i <= steam_notifications_row; ++i) {
    const float ry = steam_panel_sidebar_y(l, i);
    const bool focus = g_steam_focus == steam_focus_zone::sidebar && g_steam_sidebar_idx == i;
    const bool active = static_cast<int>(g_steam_panel) == i - steam_search_row + 1;
    const bool hover = ptr_in(ax, ry, l.sb_inner_w, sy(42));
    fill_rrect(ax, ry, l.sb_inner_w, sy(42), sc(8),
               active || hover ? g_br_stm_blue_dim : g_br_stm_panel_hi);
    if (focus) stroke_rrect(ax, ry, l.sb_inner_w, sy(42), sc(8), g_br_stm_blue_hi, sc(2));
    draw_steam_panel_icon(i, ax+sx(27), ry+sy(21), g_br_stm_blue_hi);
    text_out_line(g_f_body, ax+sx(51), ry, l.sb_inner_w-sx(60), sy(42),
                  action_labels[i-steam_search_row], g_br_stm_white,
                  DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  }

  // Bottom sidebar actions (signed in only)
  if (g_steam_signed_in) {
    struct util_row { float y; const wchar_t* label; int idx; };
    const util_row utils[2] = {
        {l.relink_y, L"Re-Link QR", steam_relink_row},
        {l.signout_y, L"Sign Out", steam_signout_row},
    };
    for (const auto& u : utils) {
      const bool foc =
          (g_steam_focus == steam_focus_zone::sidebar && g_steam_sidebar_idx == u.idx);
      const bool hov = ptr_in(ax, u.y, l.sb_inner_w, l.util_h);
      fill_rrect(ax, u.y, l.sb_inner_w, l.util_h, sc(8.0f),
                 hov ? g_br_stm_blue_dim : g_br_stm_panel_hi);
      stroke_rrect(ax, u.y, l.sb_inner_w, l.util_h, sc(8.0f),
                   foc ? g_br_stm_blue_hi : g_br_stm_border,
                   foc ? sc(2.0f) : sc(1.0f));
      text_out_line(g_f_small, ax + sx(12.0f), u.y, l.sb_inner_w - sx(24.0f),
                    l.util_h, u.label,
                    (foc || hov) ? g_br_stm_white : g_br_stm_gray,
                    DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
  }

  if (g_steam_panel != steam_panel::none && !g_detail_open) {
    draw_steam_panel(l);
    draw_controller_footer({{L'A', L"Select"}, {L'B', L"Close"}});
    return;
  }

  // 2. CONTENT AREA (switches by section)
  if (g_steam_section == steam_section::library) {
    const int total = static_cast<int>(g_steam_library.size());
    if (total == 0) {
      fill_rrect(l.cnt_x, l.cnt_y + sy(24.0f), l.cnt_w, sy(140.0f), sc(14.0f),
                 g_br_stm_panel);
      stroke_rrect(l.cnt_x, l.cnt_y + sy(24.0f), l.cnt_w, sy(140.0f), sc(14.0f),
                   g_br_stm_border, sc(1.1f));
      text_out_line(g_f_h2, l.cnt_x + sx(28.0f), l.cnt_y + sy(52.0f),
                    l.cnt_w - sx(56.0f), sy(32.0f), L"No Steam games in library",
                    g_br_stm_white);
      text_out_line(g_f_body, l.cnt_x + sx(28.0f), l.cnt_y + sy(92.0f),
                    l.cnt_w - sx(56.0f), sy(26.0f),
                    g_steam_signed_in
                        ? L"Press Refresh to reload your owned Steam titles."
                        : L"Sign in with Steam QR or browse the Store from the sidebar.",
                    g_br_stm_gray);
    } else {
      const int sel_clamped = std::clamp(g_steam_selected, 0, total - 1);
      const int total_rows = (total + l.lib_cols - 1) / l.lib_cols;
      const int sel_row = sel_clamped / l.lib_cols;
      int start_row = 0;
      if (total_rows > l.lib_vis_rows) {
        start_row = std::clamp(sel_row - l.lib_vis_rows + 1, 0,
                               total_rows - l.lib_vis_rows);
      }
      const bool content_foc = (g_steam_focus == steam_focus_zone::content);
      for (int i = start_row * l.lib_cols; i < total; ++i) {
        const int r = (i / l.lib_cols) - start_row;
        const int c = i % l.lib_cols;
        if (r >= l.lib_vis_rows) break;
        const auto& it = g_steam_library[i];
        const float cx = l.cnt_x + c * (l.lib_card_w + l.lib_gap);
        const float cy = l.cnt_y + r * l.lib_row_pitch;
        const bool sel = (i == sel_clamped) && content_foc;
        const bool hov = !sel && !g_detail_open &&
                         ptr_in(cx, cy, l.lib_card_w, l.lib_card_h);
        const float scale = sel ? 1.03f : (hov ? 1.015f : 1.0f);
        const float dw = l.lib_card_w * scale;
        const float dh = l.lib_card_h * scale;
        const float dx = cx - (dw - l.lib_card_w) * 0.5f;
        const float dy = cy - (dh - l.lib_card_h) * 0.5f;
        const float rad = sc(10.0f);

        fill_rrect(dx, dy, dw, dh, rad, g_br_stm_panel);
        ID2D1Bitmap* art = nullptr;
        if (it.app_id > 0 && it.app_id != 480) {
          art = get_portrait_bitmap("steam_portrait_" + std::to_string(it.app_id));
          if (!art) art = get_cover_bitmap("steam_" + std::to_string(it.app_id));
        } else {
          art = get_cover_bitmap(wstring_to_utf8(it.title));
        }
        if (art) {
          draw_clipped_cover(art, dx, dy, dw, dh, rad, 1.0f, false);
        } else {
          text_out(g_f_small, dx + sx(12.0f), dy + sy(12.0f), dw - sx(24.0f),
                   dh - sy(24.0f), it.title.c_str(), g_br_stm_gray,
                   DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }

        if (it.installed) {
          const float bx = dx + sx(8.0f);
          const float by = dy + sy(8.0f);
          const float bw = sx(74.0f);
          const float bh = sy(22.0f);
          fill_rrect(bx, by, bw, bh, sc(6.0f), g_br_stm_blue);
          text_out_line(g_f_btn, bx, by, bw, bh, L"Installed", g_br_stm_white,
                        DWRITE_TEXT_ALIGNMENT_CENTER,
                        DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }

        if (it.downloading || it.queued) {
          const float px = dx + sx(8.0f);
          const float pw = dw - sx(16.0f);
          const float py = dy + dh - sy(12.0f);
          const float ph = sy(6.0f);
          fill_rrect(px, py, pw, ph, ph * 0.5f, g_br_stm_track);
          if (it.downloading) {
            fill_rrect(px, py, pw * std::clamp(it.download_pct, 0.04f, 1.0f),
                       ph, ph * 0.5f, g_br_stm_blue);
          }
        }

        stroke_rrect(dx, dy, dw, dh, rad,
                     sel ? g_br_stm_blue_hi
                         : (hov ? g_br_stm_blue : g_br_stm_border),
                     sel ? sc(2.6f) : (hov ? sc(1.8f) : sc(1.0f)));

        text_out_line(g_f_small, cx, cy + l.lib_card_h + sy(4.0f), l.lib_card_w,
                      l.lib_label_h, it.title.c_str(),
                      (sel || hov) ? g_br_stm_white : g_br_stm_gray,
                      DWRITE_TEXT_ALIGNMENT_LEADING,
                      DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      }
      draw_steam_scrollbar(l.cnt_x + l.cnt_w + sx(12.0f), l.cnt_y,
                           l.lib_vis_rows * l.lib_row_pitch - l.lib_row_gap,
                           start_row, l.lib_vis_rows, total_rows);
    }
  } else if (g_steam_section == steam_section::store) {
    ensure_store_category_loaded(g_store_category, false);
    const wchar_t* cat_names[3] = {L"Top Sellers", L"Specials", L"New Releases"};
    const bool in_chips =
        (g_steam_focus == steam_focus_zone::content && g_store_row < 0);
    for (int i = 0; i < 3; ++i) {
      const float fx = l.cnt_x + i * (l.chip_w + l.chip_gap);
      const bool sel = (i == g_store_category);
      const bool foc = in_chips && sel;
      const bool hov = !sel && ptr_in(fx, l.chip_y, l.chip_w, l.chip_h);
      fill_rrect(fx, l.chip_y, l.chip_w, l.chip_h, l.chip_h * 0.5f,
                 sel ? g_br_stm_blue
                     : (hov ? g_br_stm_blue_dim : g_br_stm_panel));
      stroke_rrect(fx, l.chip_y, l.chip_w, l.chip_h, l.chip_h * 0.5f,
                   foc ? g_br_stm_white
                       : (sel ? g_br_stm_blue_hi : g_br_stm_border),
                   foc ? sc(2.2f) : sc(1.1f));
      text_out_line(g_f_small, fx + sx(10.0f), l.chip_y, l.chip_w - sx(20.0f),
                    l.chip_h, cat_names[i],
                    (sel || hov) ? g_br_stm_white : g_br_stm_gray,
                    DWRITE_TEXT_ALIGNMENT_CENTER,
                    DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    const float hint_x = l.cnt_x + 3.0f * (l.chip_w + l.chip_gap) + sx(12.0f);
    if (l.cnt_x + l.cnt_w > hint_x + sx(80.0f)) {
      text_out_line(g_f_small, hint_x, l.chip_y,
                    (l.cnt_x + l.cnt_w) - hint_x, l.chip_h,
                    L"Find a game with Search", g_br_stm_gray,
                    DWRITE_TEXT_ALIGNMENT_TRAILING,
                    DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }

    bool loading = false;
    bool loaded = false;
    std::string err;
    std::vector<steam_store_item> items;
    {
      std::lock_guard<std::mutex> lk(g_store_mu);
      const auto& c = g_store_cats[g_store_category];
      loading = c.loading;
      loaded = c.loaded;
      err = c.err;
      items = c.items;
    }
    for (auto& si : items) {
      sync_store_item_with_library(si);
      queue_steam_item_art(si.app_id, si.title, {}, false);
    }

    if (loading && items.empty()) {
      text_out_line(g_f_body, l.cnt_x, l.store_y0 + sy(18.0f), l.cnt_w,
                    sy(32.0f), L"Loading store...", g_br_stm_blue_hi);
    } else if (!err.empty() && items.empty()) {
      fill_rrect(l.cnt_x, l.store_y0, l.cnt_w, sy(92.0f), sc(12.0f), g_br_stm_panel);
      stroke_rrect(l.cnt_x, l.store_y0, l.cnt_w, sy(92.0f), sc(12.0f),
                   g_br_stm_danger, sc(1.2f));
      const std::wstring werr = utf8_to_wstring(err);
      text_out_line(g_f_body, l.cnt_x + sx(20.0f), l.store_y0 + sy(16.0f),
                    l.cnt_w - sx(40.0f), sy(28.0f), werr.c_str(), g_br_stm_white);
      text_out_line(g_f_small, l.cnt_x + sx(20.0f), l.store_y0 + sy(48.0f),
                    l.cnt_w - sx(40.0f), sy(24.0f),
                    L"Select a category chip to retry", g_br_stm_gray);
    } else if (loaded && items.empty()) {
      text_out_line(g_f_body, l.cnt_x, l.store_y0 + sy(18.0f), l.cnt_w,
                    sy(32.0f), L"No titles available in this category.",
                    g_br_stm_gray);
    } else {
      const int total = static_cast<int>(items.size());
      const int sel_clamped = std::clamp(g_store_row, 0, std::max(0, total - 1));
      int start_row = 0;
      if (total > l.store_vis_rows) {
        start_row = std::clamp(sel_clamped - l.store_vis_rows / 2, 0,
                               total - l.store_vis_rows);
      }
      const bool row_foc =
          (g_steam_focus == steam_focus_zone::content && g_store_row >= 0);
      for (int i = start_row; i < total && (i - start_row) < l.store_vis_rows; ++i) {
        const auto& si = items[i];
        const float ry = l.store_y0 + (i - start_row) * l.store_pitch;
        const bool sel = row_foc && (i == sel_clamped);
        const bool hov = !sel && !g_detail_open &&
                         ptr_in(l.cnt_x, ry, l.cnt_w, l.store_row_h);
        fill_rrect(l.cnt_x, ry, l.cnt_w, l.store_row_h, sc(10.0f),
                   (sel || hov) ? g_br_stm_panel_hi : g_br_stm_panel);
        stroke_rrect(l.cnt_x, ry, l.cnt_w, l.store_row_h, sc(10.0f),
                     sel ? g_br_stm_blue_hi
                         : (hov ? g_br_stm_blue : g_br_stm_border),
                     sel ? sc(2.2f) : sc(1.0f));

        // 16:9 header thumb
        const float th = l.store_row_h - sy(18.0f);
        const float tw = th * (16.0f / 9.0f);
        const float tx = l.cnt_x + sx(10.0f);
        const float ty = ry + sy(9.0f);
        fill_rrect(tx, ty, tw, th, sc(6.0f), g_br_stm_track);
        ID2D1Bitmap* thumb = get_cover_bitmap("steam_" + std::to_string(si.app_id));
        if (thumb) {
          draw_clipped_cover(thumb, tx, ty, tw, th, sc(6.0f), 1.0f, false);
        }

        // Right-side badges & price layout
        float right_cursor = l.cnt_x + l.cnt_w - sx(18.0f);
        const std::wstring wprice = utf8_to_wstring(
            si.price_str.empty() ? "Steam Store" : si.price_str);
        const float pw = std::max(sx(64.0f),
                                  measure_text_width(g_f_nav, wprice.c_str()) + sx(8.0f));
        right_cursor -= pw;
        text_out_line(g_f_nav, right_cursor, ry, pw, l.store_row_h,
                      wprice.c_str(),
                      si.discounted ? g_br_stm_green_txt : g_br_stm_white,
                      DWRITE_TEXT_ALIGNMENT_TRAILING,
                      DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

        if (si.discounted && !si.original_price_str.empty()) {
          const std::wstring wold = utf8_to_wstring(si.original_price_str);
          const float ow = measure_text_width(g_f_small, wold.c_str());
          right_cursor -= (ow + sx(12.0f));
          text_out_line(g_f_small, right_cursor, ry, ow + sx(2.0f), l.store_row_h,
                        wold.c_str(), g_br_stm_gray,
                        DWRITE_TEXT_ALIGNMENT_LEADING,
                        DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
          const float strike_y = ry + l.store_row_h * 0.5f;
          g_ctx->DrawLine({right_cursor, strike_y}, {right_cursor + ow, strike_y},
                          g_br_stm_gray, sc(1.3f));
        }

        if (si.discounted && si.discount_percent > 0) {
          const std::wstring dbadge = L"-" + std::to_wstring(si.discount_percent) + L"%";
          const float dw = std::max(sx(56.0f),
                                    measure_text_width(g_f_btn, dbadge.c_str()) + sx(18.0f));
          const float dh = sy(28.0f);
          right_cursor -= (dw + sx(12.0f));
          const float dy = ry + (l.store_row_h - dh) * 0.5f;
          fill_rrect(right_cursor, dy, dw, dh, sc(6.0f), g_br_stm_green_bg);
          text_out_line(g_f_btn, right_cursor, dy, dw, dh, dbadge.c_str(),
                        g_br_stm_green_txt, DWRITE_TEXT_ALIGNMENT_CENTER,
                        DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }

        if (si.owned) {
          const float ow_pill = sx(94.0f);
          const float oh_pill = sy(26.0f);
          right_cursor -= (ow_pill + sx(14.0f));
          const float oy = ry + (l.store_row_h - oh_pill) * 0.5f;
          fill_rrect(right_cursor, oy, ow_pill, oh_pill, oh_pill * 0.5f,
                     g_br_stm_blue_dim);
          stroke_rrect(right_cursor, oy, ow_pill, oh_pill, oh_pill * 0.5f,
                       g_br_stm_blue_hi, sc(1.0f));
          text_out_line(g_f_btn, right_cursor, oy, ow_pill, oh_pill,
                        L"In Library", g_br_stm_blue_hi,
                        DWRITE_TEXT_ALIGNMENT_CENTER,
                        DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }

        const float name_x = tx + tw + sx(16.0f);
        const float name_w = std::max(sx(120.0f), right_cursor - name_x - sx(16.0f));
        const std::wstring wtitle = utf8_to_wstring(si.title);
        text_out_line(g_f_nav, name_x, ry + sy(16.0f), name_w, sy(28.0f),
                      wtitle.c_str(), g_br_stm_white,
                      DWRITE_TEXT_ALIGNMENT_LEADING,
                      DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        const std::wstring wmeta =
            si.genres.empty() ? (L"App " + std::to_wstring(si.app_id))
                              : utf8_to_wstring(si.genres);
        text_out_line(g_f_small, name_x, ry + sy(48.0f), name_w, sy(24.0f),
                      wmeta.c_str(), g_br_stm_gray,
                      DWRITE_TEXT_ALIGNMENT_LEADING,
                      DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      }
      draw_steam_scrollbar(l.cnt_x + l.cnt_w + sx(12.0f), l.store_y0,
                           l.store_vis_rows * l.store_pitch - l.store_row_gap,
                           start_row, l.store_vis_rows, total);
    }
  } else {
    // DOWNLOADS section
    text_out_line(g_f_h2, l.cnt_x, l.cnt_y, l.cnt_w, sy(32.0f),
                  L"Active Downloads", g_br_stm_white);
    const auto dls = get_active_steam_downloads();
    if (dls.empty()) {
      fill_rrect(l.cnt_x, l.dl_y0, l.cnt_w, sy(110.0f), sc(12.0f), g_br_stm_panel);
      stroke_rrect(l.cnt_x, l.dl_y0, l.cnt_w, sy(110.0f), sc(12.0f),
                   g_br_stm_border, sc(1.0f));
      text_out_line(g_f_body, l.cnt_x, l.dl_y0, l.cnt_w, sy(110.0f),
                    L"No active downloads", g_br_stm_gray,
                    DWRITE_TEXT_ALIGNMENT_CENTER,
                    DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    } else {
      const int total = static_cast<int>(dls.size());
      const int sel_clamped = std::clamp(g_dl_selected, 0, total - 1);
      int start_row = 0;
      if (total > l.dl_vis_rows) {
        start_row = std::clamp(sel_clamped - l.dl_vis_rows / 2, 0,
                               total - l.dl_vis_rows);
      }
      const bool content_foc = (g_steam_focus == steam_focus_zone::content);
      for (int i = start_row; i < total && (i - start_row) < l.dl_vis_rows; ++i) {
        const auto& dj = dls[i];
        const float ry = l.dl_y0 + (i - start_row) * l.dl_pitch;
        const bool sel = content_foc && (i == sel_clamped);
        const bool hov = !sel && !g_detail_open &&
                         ptr_in(l.cnt_x, ry, l.cnt_w, l.dl_row_h);
        fill_rrect(l.cnt_x, ry, l.cnt_w, l.dl_row_h, sc(10.0f),
                   (sel || hov) ? g_br_stm_panel_hi : g_br_stm_panel);
        stroke_rrect(l.cnt_x, ry, l.cnt_w, l.dl_row_h, sc(10.0f),
                     sel ? g_br_stm_blue_hi : g_br_stm_border,
                     sel ? sc(2.2f) : sc(1.0f));

        const float btn_x = l.cnt_x + l.cnt_w - sx(18.0f) - l.dl_cancel_w;
        const float btn_y = ry + (l.dl_row_h - l.dl_cancel_h) * 0.5f;
        const bool btn_hov = ptr_in(btn_x, btn_y, l.dl_cancel_w, l.dl_cancel_h);
        fill_rrect(btn_x, btn_y, l.dl_cancel_w, l.dl_cancel_h, sc(8.0f),
                   btn_hov ? g_br_stm_danger : g_br_stm_track);
        stroke_rrect(btn_x, btn_y, l.dl_cancel_w, l.dl_cancel_h, sc(8.0f),
                     (sel || btn_hov) ? g_br_stm_white : g_br_stm_border,
                     sc(1.2f));
        text_out_line(g_f_small, btn_x, btn_y, l.dl_cancel_w, l.dl_cancel_h,
                      L"Cancel", g_br_stm_white, DWRITE_TEXT_ALIGNMENT_CENTER,
                      DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

        const float info_x = l.cnt_x + sx(20.0f);
        const float info_w = std::max(sx(140.0f), btn_x - info_x - sx(20.0f));
        text_out_line(g_f_nav, info_x, ry + sy(12.0f), info_w, sy(26.0f),
                      dj.title.c_str(), g_br_stm_white);

        const int pct_int = (int)std::lround(dj.download_pct * 100.0f);
        const std::wstring pct_state =
            dj.queued
                ? L"Queued"
                : (std::to_wstring(pct_int) + L"%  ·  " +
                   (dj.status_str.empty() ? L"Downloading" : dj.status_str));
        text_out_line(g_f_small, info_x, ry + sy(40.0f), info_w, sy(20.0f),
                      pct_state.c_str(), g_br_stm_blue_hi);

        const float bar_y = ry + sy(68.0f);
        const float bar_h = sy(10.0f);
        fill_rrect(info_x, bar_y, info_w, bar_h, bar_h * 0.5f, g_br_stm_track);
        if (dj.downloading) {
          fill_rrect(info_x, bar_y,
                     info_w * std::clamp(dj.download_pct, 0.02f, 1.0f), bar_h,
                     bar_h * 0.5f, g_br_stm_blue);
        }
      }
      draw_steam_scrollbar(l.cnt_x + l.cnt_w + sx(12.0f), l.dl_y0,
                           l.dl_vis_rows * l.dl_pitch - l.dl_row_gap,
                           start_row, l.dl_vis_rows, total);
    }
  }

  // 3. SIGNED-OUT (OR RE-LINK) CENTERED NAVY QR PANEL OVER DIMMED LIBRARY GRID
  const bool show_signin_panel =
      (!g_steam_signed_in && g_steam_section == steam_section::library && !g_detail_open) ||
      (g_steam_relink_modal && qr_active && !g_detail_open);
  if (show_signin_panel) {
    g_ctx->FillRectangle(D2D1::RectF(l.sb_x + l.sb_w, l.sb_y, g_w, g_h),
                         g_br_stm_scrim);
    fill_rrect(l.qr_panel_x, l.qr_panel_y, l.qr_panel_w, l.qr_panel_h,
               sc(16.0f), g_br_stm_panel);
    stroke_rrect(l.qr_panel_x, l.qr_panel_y, l.qr_panel_w, l.qr_panel_h,
                 sc(16.0f), g_br_stm_border, sc(1.4f));

    const float px = l.qr_panel_x + sx(28.0f);
    const float pw = l.qr_panel_w - sx(56.0f);
    text_out_line(g_f_h2, px, l.qr_panel_y + sy(22.0f), pw, sy(34.0f),
                  L"Sign in with Steam", g_br_stm_white,
                  DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    text_out_line(g_f_small, px, l.qr_panel_y + sy(58.0f), pw, sy(24.0f),
                  g_steam_status_line.c_str(), g_br_stm_blue_hi,
                  DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    if (qr_active) {
      draw_qr_in_box(l.qr_box_x, l.qr_box_y, l.qr_box_sz);
      text_out(g_f_small, px, l.qr_box_y + l.qr_box_sz + sy(16.0f), pw, sy(52.0f),
               L"Scan with the Steam Mobile app to link your account.",
               g_br_stm_gray, DWRITE_TEXT_ALIGNMENT_CENTER,
               DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    } else {
      fill_rrect(l.qr_box_x, l.qr_box_y, l.qr_box_sz, l.qr_box_sz, sc(12.0f),
                 g_br_stm_track);
      stroke_rrect(l.qr_box_x, l.qr_box_y, l.qr_box_sz, l.qr_box_sz, sc(12.0f),
                   g_br_stm_border, sc(1.0f));
      text_out(g_f_body, l.qr_box_x + sx(16.0f), l.qr_box_y,
               l.qr_box_sz - sx(32.0f), l.qr_box_sz,
               L"Generating Steam QR code...", g_br_stm_gray,
               DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      const bool rhov = ptr_in(l.qr_retry_x, l.qr_retry_y, l.qr_retry_w, l.qr_retry_h);
      fill_rrect(l.qr_retry_x, l.qr_retry_y, l.qr_retry_w, l.qr_retry_h,
                 sc(8.0f), rhov ? g_br_stm_blue_hi : g_br_stm_blue);
      text_out_line(g_f_small, l.qr_retry_x, l.qr_retry_y, l.qr_retry_w,
                    l.qr_retry_h, L"Retry QR Code", g_br_stm_white,
                    DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
  }

  // 4. DETAIL OVERLAY (~46% right-side drawer over scrim)
  if (g_detail_open) {
    g_ctx->FillRectangle(D2D1::RectF(0.0f, l.sb_y, g_w, g_h), g_br_stm_scrim);
    fill_rrect(l.det_x, l.det_y, l.det_w, l.det_h, sc(16.0f), g_br_stm_panel);
    stroke_rrect(l.det_x, l.det_y, l.det_w, l.det_h, sc(16.0f),
                 g_br_stm_border, sc(1.4f));

    // Resolve live state for g_detail_app_id
    bool is_owned = false, is_installed = false, is_downloading = false, is_queued = false;
    float dl_pct = 0.0f;
    std::wstring title = utf8_to_wstring(g_detail_store_snapshot.title);
    std::wstring size_w, dl_status_w;
    for (const auto& lib : g_steam_library) {
      if (lib.app_id == g_detail_app_id && g_detail_app_id != 0) {
        is_owned = true;
        is_installed = lib.installed;
        is_downloading = lib.downloading;
        is_queued = lib.queued;
        dl_pct = lib.download_pct;
        size_w = lib.size_str;
        dl_status_w = lib.status_str;
        if (!lib.title.empty()) title = lib.title;
        break;
      }
    }
    if (!is_owned && !g_detail_from_store) {
      is_owned = true;
      is_installed = g_detail_lib_snapshot.installed;
      is_downloading = g_detail_lib_snapshot.downloading;
      is_queued = g_detail_lib_snapshot.queued;
      dl_pct = g_detail_lib_snapshot.download_pct;
      size_w = g_detail_lib_snapshot.size_str;
      dl_status_w = g_detail_lib_snapshot.status_str;
      if (title.empty()) title = g_detail_lib_snapshot.title;
    }

    steam_store_item detail_data = g_detail_store_snapshot;
    if (g_detail_app_id > 0) {
      std::lock_guard<std::mutex> lk(g_store_mu);
      auto dit = g_store_details.find(g_detail_app_id);
      if (dit != g_store_details.end() && dit->second.loaded &&
          dit->second.detail.app_id == g_detail_app_id) {
        if (detail_data.short_description.empty())
          detail_data.short_description = dit->second.detail.short_description;
        if (detail_data.genres.empty())
          detail_data.genres = dit->second.detail.genres;
        if (detail_data.price_str.empty())
          detail_data.price_str = dit->second.detail.price_str;
        if (detail_data.original_price_str.empty())
          detail_data.original_price_str = dit->second.detail.original_price_str;
        if (!detail_data.discounted && dit->second.detail.discounted) {
          detail_data.discounted = dit->second.detail.discounted;
          detail_data.discount_percent = dit->second.detail.discount_percent;
        }
      }
    }

    const float ix = l.det_x + l.det_pad;
    const float iw = l.det_w - 2.0f * l.det_pad;

    if (g_detail_buy_qr) {
      // BUY HANDOFF body
      text_out_line(g_f_h2, ix, l.det_y + sy(26.0f), iw, sy(36.0f),
                    L"Buy on Steam", g_br_stm_white);
      text_out_line(g_f_nav, ix, l.det_y + sy(66.0f), iw, sy(28.0f),
                    title.c_str(), g_br_stm_blue_hi);
      const std::string store_url =
          "https://store.steampowered.com/app/" +
          std::to_string(g_detail_app_id) + "/";
      const float qsz = sc(240.0f);
      const float qx = l.det_x + (l.det_w - qsz) * 0.5f;
      const float qy = l.det_y + sy(118.0f);
      draw_qr_for_text(store_url, qx, qy, qsz);

      text_out(g_f_body, ix, qy + qsz + sy(20.0f), iw, sy(88.0f),
               L"Scan to buy in the Steam app. Then press Refresh - your game appears in the library, ready to download.",
               g_br_stm_gray, DWRITE_TEXT_ALIGNMENT_CENTER,
               DWRITE_PARAGRAPH_ALIGNMENT_NEAR);

      const bool act_hov = ptr_in(l.det_act_x, l.det_act_y, l.det_act_w, l.det_act_h);
      const bool act_foc = (g_detail_btn == 0);
      fill_rrect(l.det_act_x, l.det_act_y, l.det_act_w, l.det_act_h, sc(10.0f),
                 act_hov ? g_br_stm_blue_hi : g_br_stm_blue);
      if (act_foc) {
        stroke_rrect(l.det_act_x, l.det_act_y, l.det_act_w, l.det_act_h,
                     sc(10.0f), g_br_stm_white, sc(2.0f));
      }
      text_out_line(g_f_nav, l.det_act_x, l.det_act_y, l.det_act_w, l.det_act_h,
                    L"Refresh Library", g_br_stm_white,
                    DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    } else {
      // DETAIL body
      const float art_y = l.det_y + l.det_pad;
      fill_rrect(ix, art_y, iw, l.det_art_h, sc(12.0f), g_br_stm_track);
      ID2D1Bitmap* hdr = nullptr;
      if (g_detail_app_id > 0 && g_detail_app_id != 480) {
        const std::string ckey = "steam_" + std::to_string(g_detail_app_id);
        queue_steam_item_art(g_detail_app_id, wstring_to_utf8(title), {}, false);
        hdr = get_cover_bitmap(ckey);
        if (!hdr) hdr = get_portrait_bitmap("steam_portrait_" + std::to_string(g_detail_app_id));
      } else {
        hdr = get_cover_bitmap(wstring_to_utf8(title));
      }
      if (hdr) {
        draw_clipped_cover(hdr, ix, art_y, iw, l.det_art_h, sc(12.0f), 1.0f, false);
      }
      stroke_rrect(ix, art_y, iw, l.det_art_h, sc(12.0f), g_br_stm_border, sc(1.0f));

      float y = art_y + l.det_art_h + sy(18.0f);
      const float tw_t = measure_text_width(g_f_h2, title.c_str());
      IDWriteTextFormat* tfmt = (tw_t > iw && g_f_nav) ? g_f_nav : g_f_h2;
      text_out_line(tfmt, ix, y, iw, sy(36.0f), title.c_str(), g_br_stm_white);
      y += sy(40.0f);

      const std::wstring status_tag =
          is_installed
              ? L"Installed"
              : (is_owned ? L"In library" : L"Store");
      std::wstring meta = L"App " + std::to_wstring(g_detail_app_id) +
                          L"  ·  " + status_tag;
      if (!size_w.empty()) meta += L"  ·  " + size_w;
      text_out_line(g_f_small, ix, y, iw, sy(24.0f), meta.c_str(), g_br_stm_blue_hi);
      y += sy(26.0f);

      if (!detail_data.genres.empty()) {
        const std::wstring wgenres = utf8_to_wstring(detail_data.genres);
        text_out_line(g_f_small, ix, y, iw, sy(22.0f), wgenres.c_str(),
                      g_br_stm_gray);
        y += sy(26.0f);
      }

      if (!detail_data.short_description.empty()) {
        const std::wstring wdesc = utf8_to_wstring(detail_data.short_description);
        const float desc_limit = l.det_act_y - sy(54.0f) - y;
        if (desc_limit > sy(36.0f)) {
          text_out(g_f_body, ix, y + sy(6.0f), iw, desc_limit, wdesc.c_str(),
                   g_br_stm_gray);
        }
      }

      if (is_downloading || is_queued) {
        const float bar_y = l.det_act_y - sy(38.0f);
        const float bar_h = sy(10.0f);
        const int pct_int = (int)std::lround(dl_pct * 100.0f);
        const std::wstring ptxt =
            is_queued ? L"Queued"
                      : (dl_status_w.empty()
                             ? L"Downloading " + std::to_wstring(pct_int) + L"%"
                             : dl_status_w);
        text_out_line(g_f_small, ix, bar_y - sy(24.0f), iw, sy(20.0f),
                      ptxt.c_str(), g_br_stm_blue_hi);
        fill_rrect(ix, bar_y, iw, bar_h, bar_h * 0.5f, g_br_stm_track);
        if (is_downloading) {
          fill_rrect(ix, bar_y, iw * std::clamp(dl_pct, 0.02f, 1.0f), bar_h,
                     bar_h * 0.5f, g_br_stm_blue);
        }
      } else if (is_owned && !is_installed && !dl_status_w.empty()) {
        text_out(g_f_small, ix, l.det_act_y - sy(48.0f), iw, sy(40.0f),
                 dl_status_w.c_str(), g_br_stm_blue_hi);
      } else if (!is_owned) {
        // Unowned store price line above "Buy on Steam"
        float px_cur = ix;
        const float py_price = l.det_act_y - sy(40.0f);
        if (detail_data.discounted && detail_data.discount_percent > 0) {
          const std::wstring db = L"-" + std::to_wstring(detail_data.discount_percent) + L"%";
          const float dbw = std::max(sx(56.0f), measure_text_width(g_f_btn, db.c_str()) + sx(16.0f));
          fill_rrect(px_cur, py_price, dbw, sy(26.0f), sc(6.0f), g_br_stm_green_bg);
          text_out_line(g_f_btn, px_cur, py_price, dbw, sy(26.0f), db.c_str(),
                        g_br_stm_green_txt, DWRITE_TEXT_ALIGNMENT_CENTER,
                        DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
          px_cur += dbw + sx(10.0f);
        }
        if (detail_data.discounted && !detail_data.original_price_str.empty()) {
          const std::wstring wold = utf8_to_wstring(detail_data.original_price_str);
          const float ow = measure_text_width(g_f_small, wold.c_str());
          text_out_line(g_f_small, px_cur, py_price, ow + sx(2.0f), sy(26.0f),
                        wold.c_str(), g_br_stm_gray,
                        DWRITE_TEXT_ALIGNMENT_LEADING,
                        DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
          g_ctx->DrawLine({px_cur, py_price + sy(13.0f)},
                          {px_cur + ow, py_price + sy(13.0f)},
                          g_br_stm_gray, sc(1.3f));
          px_cur += ow + sx(10.0f);
        }
        const std::wstring wprice = utf8_to_wstring(
            detail_data.price_str.empty() ? "Steam Store" : detail_data.price_str);
        text_out_line(g_f_nav, px_cur, py_price, ix + iw - px_cur, sy(26.0f),
                      wprice.c_str(),
                      detail_data.discounted ? g_br_stm_green_txt : g_br_stm_white,
                      DWRITE_TEXT_ALIGNMENT_LEADING,
                      DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      }

      // Contextual primary action button
      const wchar_t* act_label = L"Buy on Steam";
      ID2D1SolidColorBrush* act_bg = g_br_stm_green_bg;
      if (is_downloading || is_queued) {
        act_label = L"Cancel";
        act_bg = g_br_stm_danger;
      } else if (is_installed) {
        act_label = L"Launch on Xbox";
        act_bg = g_br_stm_blue;
      } else if (is_owned) {
        act_label = L"Download";
        act_bg = g_br_stm_blue;
      }
      const bool act_hov = ptr_in(l.det_act_x, l.det_act_y, l.det_act_w, l.det_act_h);
      const bool act_foc = (g_detail_btn == 0);
      fill_rrect(l.det_act_x, l.det_act_y, l.det_act_w, l.det_act_h, sc(10.0f),
                 act_bg);
      stroke_rrect(l.det_act_x, l.det_act_y, l.det_act_w, l.det_act_h, sc(10.0f),
                   (act_foc || act_hov) ? g_br_stm_white : g_br_stm_border,
                   act_foc ? sc(2.2f) : sc(1.2f));
      text_out_line(g_f_nav, l.det_act_x, l.det_act_y, l.det_act_w, l.det_act_h,
                    act_label, g_br_stm_white, DWRITE_TEXT_ALIGNMENT_CENTER,
                    DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }

    // Back button
    const bool back_hov = ptr_in(l.det_back_x, l.det_back_y, l.det_back_w, l.det_back_h);
    const bool back_foc = (g_detail_btn == 1);
    fill_rrect(l.det_back_x, l.det_back_y, l.det_back_w, l.det_back_h, sc(10.0f),
               back_hov ? g_br_stm_panel_hi : g_br_stm_track);
    stroke_rrect(l.det_back_x, l.det_back_y, l.det_back_w, l.det_back_h, sc(10.0f),
                 (back_foc || back_hov) ? g_br_stm_white : g_br_stm_border,
                 back_foc ? sc(2.2f) : sc(1.0f));
    text_out_line(g_f_small, l.det_back_x, l.det_back_y, l.det_back_w,
                  l.det_back_h, L"Back", g_br_stm_white,
                  DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  }

  // 5. CONTROLLER FOOTER (only drawn when controller active)
  if (g_detail_open && g_detail_buy_qr) {
    draw_controller_footer({{L'A', L"Refresh Library"}, {L'B', L"Back"}});
  } else if (g_detail_open) {
    draw_controller_footer({{L'A', L"Confirm"}, {L'B', L"Close"}});
  } else if (g_steam_section == steam_section::downloads) {
    draw_controller_footer({{L'A', L"Cancel Download"}, {L'X', L"Refresh"}});
  } else {
    draw_controller_footer(
        {{L'A', L"Select"}, {L'X', L"Refresh"}, {L'Y', L"QR Login"}});
  }
}

// ============================================================================
// SCREEN 4: TOOLS & LAN FILE TRANSFER (QR Code + Live Progress + System + Logs)
// ============================================================================
void draw_tools_screen() {
  const float pad_x = sx(44.0f);
  const float top_y = sy(108.0f);
  const float full_w = g_w - 2.0f * pad_x;
  const float full_h = g_h - top_y - sy(54.0f);
  const float gap = sx(18.0f);

  const float left_w = full_w * 0.42f;
  const float right_x = pad_x + left_w + gap;
  const float right_w = full_w - left_w - gap;

  // Left Card: LAN File Transfer & Scannable QR Code (NEVER CLIPPED!)
  draw_surface(pad_x, top_y, left_w, full_h, 24.0f);
  text_out(g_f_h2, pad_x + sx(26.0f), top_y + sy(22.0f), left_w - sx(52.0f),
           sy(34.0f), L"LAN File Transfer", g_br_white);
  text_out(g_f_small, pad_x + sx(26.0f), top_y + sy(56.0f), left_w - sx(52.0f),
           sy(42.0f),
           L"Scan with your phone or open this URL on your PC to upload games, .zip files, cover art, or download from URL.",
           g_br_dim);

  // Big clear URL pill
  const float url_y = top_y + sy(106.0f);
  fill_rrect(pad_x + sx(24.0f), url_y, left_w - sx(48.0f), sy(44.0f),
             sy(22.0f), g_br_glass2);
  stroke_rrect(pad_x + sx(24.0f), url_y, left_w - sx(48.0f), sy(44.0f),
               sy(22.0f), g_br_accent, sc(1.2f));
  text_out(g_f_nav, pad_x + sx(24.0f), url_y, left_w - sx(48.0f), sy(44.0f),
           g_transfer_url.empty() ? L"Starting LAN Server..."
                                  : g_transfer_url.c_str(),
           g_br_accent, DWRITE_TEXT_ALIGNMENT_CENTER,
           DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

  // Perfectly centered crisp QR code
  const float qr_top = url_y + sy(58.0f);
  const float qr_avail_h = full_h - sy(274.0f);
  const float qr_box = std::min(left_w - sx(68.0f), qr_avail_h);
  if (g_qr_size > 0 && qr_box > 40.0f) {
    draw_qr_in_box(pad_x + (left_w - qr_box) * 0.5f, qr_top, qr_box);
  }

  // Live Upload Progress Bar & Status at bottom of Left Card
  const float st_y = top_y + full_h - sy(96.0f);
  if (g_upload_total > 0 && g_upload_done <= g_upload_total) {
    const float pct = (float)std::clamp(
        (double)g_upload_done / (double)g_upload_total, 0.0, 1.0);
    wchar_t upb[160];
    swprintf(upb, 160, L"Transferring: %.1f / %.1f MB (%d%%) %s",
             (double)g_upload_done / 1048576.0,
             (double)g_upload_total / 1048576.0, (int)(pct * 100.0f),
             g_upload_label.c_str());
    text_out(g_f_small, pad_x + sx(24.0f), st_y, left_w - sx(48.0f), sy(24.0f),
             upb, g_br_white);
    fill_rrect(pad_x + sx(24.0f), st_y + sy(28.0f), left_w - sx(48.0f),
               sy(14.0f), sy(7.0f), g_br_pill_bg);
    fill_rrect(pad_x + sx(24.0f), st_y + sy(28.0f),
               std::max(sy(14.0f), (left_w - sx(48.0f)) * pct), sy(14.0f),
               sy(7.0f), g_br_accent);
  } else {
    text_out(g_f_small, pad_x + sx(24.0f), st_y + sy(4.0f), left_w - sx(48.0f),
             sy(40.0f),
             g_transfer_status.empty() ? L"Server listening on port 9127"
                                       : g_transfer_status.c_str(),
             g_br_sub, DWRITE_TEXT_ALIGNMENT_CENTER);
  }
  if (!g_control_hint.empty()) {
    text_out(g_f_small, pad_x + sx(24.0f), top_y + full_h - sy(34.0f),
             left_w - sx(48.0f), sy(24.0f), g_control_hint.c_str(), g_br_dim,
             DWRITE_TEXT_ALIGNMENT_CENTER);
  }

  // Right Column Top: Interactive Xbox Console Tools (selectable + clickable!)
  const float sys_h = sy(322.0f);
  draw_surface(right_x, top_y, right_w, sys_h, 24.0f);
  text_out(g_f_nav, right_x + sx(24.0f), top_y + sy(16.0f), right_w * 0.45f,
           sy(28.0f),
           g_tools_title.empty() ? L"Console Tools" : g_tools_title.c_str(),
           g_br_white);
  if (!g_tool_result.empty()) {
    text_out(g_f_small, right_x + right_w * 0.44f, top_y + sy(18.0f),
             right_w * 0.56f - sx(24.0f), sy(26.0f), g_tool_result.c_str(),
             g_br_accent, DWRITE_TEXT_ALIGNMENT_TRAILING,
             DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  }

  const float trow_h = sy(38.0f);
  const float tlist_y = top_y + sy(50.0f);
  const int tmax_vis = std::max(1, (int)((sys_h - sy(62.0f)) / trow_h));
  const int tcount = (int)g_tools.size();
  const int tstart =
      tcount > tmax_vis
          ? std::clamp(g_tool_selected - tmax_vis / 2, 0, tcount - tmax_vis)
          : 0;
  for (int i = tstart; i < tcount && (i - tstart) < tmax_vis; ++i) {
    const float ry = tlist_y + (i - tstart) * trow_h;
    const float rx = right_x + sx(18.0f);
    const float rw = right_w - sx(36.0f);
    const bool sel = (i == g_tool_selected);
    if (sel) {
      fill_rrect(rx, ry, rw, trow_h - sy(5.0f), sc(12.0f), g_br_glass2);
      stroke_rrect(rx, ry, rw, trow_h - sy(5.0f), sc(12.0f), g_br_white, sc(1.6f));
    } else {
      fill_rrect(rx, ry, rw, trow_h - sy(5.0f), sc(12.0f),
                 ptr_in(rx, ry, rw, trow_h - sy(5.0f)) ? g_br_glass2 : g_br_pill_bg);
    }
    text_out_line(g_f_small, rx + sx(14.0f), ry, rw * 0.35f, trow_h - sy(5.0f),
                  g_tools[i].title.c_str(), sel ? g_br_white : g_br_sub,
                  DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    text_out_line(g_f_small, rx + rw * 0.37f, ry, rw * 0.42f, trow_h - sy(5.0f),
                  g_tools[i].desc.c_str(), g_br_dim,
                  DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    const float bw = sx(94.0f);
    const float bh = sy(24.0f);
    const float bx = rx + rw - bw - sx(10.0f);
    const float by = ry + (trow_h - sy(5.0f) - bh) * 0.5f;
    if (sel || g_tools[i].badge == L"ON") {
      draw_primary_control(bx, by, bw, bh);
      text_out_line(g_f_small, bx + sx(4.0f), by, bw - sx(8.0f), bh,
                    g_tools[i].badge.c_str(), g_br_ink,
                    DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    } else {
      fill_rrect(bx, by, bw, bh, bh * 0.5f, g_br_glass);
      text_out_line(g_f_small, bx + sx(4.0f), by, bw - sx(8.0f), bh,
                    g_tools[i].badge.c_str(), g_br_sub,
                    DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
  }

  // Right Column Bottom: Live Console Log Tail
  const float log_y = top_y + sys_h + gap;
  const float log_h = full_h - sys_h - gap;
  draw_surface(right_x, log_y, right_w, log_h, 24.0f);
  text_out(g_f_nav, right_x + sx(24.0f), log_y + sy(16.0f), right_w - sx(48.0f),
           sy(28.0f), L"Live Console Log", g_br_white);

  const float lrow_h = sy(22.0f);
  const int max_rows = std::max(1, (int)((log_h - sy(58.0f)) / lrow_h));
  const int total_logs = (int)g_log_tail.size();
  int max_off = std::max(0, total_logs - max_rows);
  g_log_scroll_offset = std::clamp(g_log_scroll_offset, 0, max_off);
  int start = std::max(0, total_logs - max_rows - g_log_scroll_offset);
  for (int i = 0; i < max_rows && (start + i) < total_logs; ++i) {
    text_out(g_f_mono, right_x + sx(22.0f), log_y + sy(48.0f) + i * lrow_h,
             right_w - sx(44.0f), lrow_h, g_log_tail[start + i].c_str(),
             g_br_sub);
  }

  const bool in_sub = !g_tools_title.empty() && g_tools_title != L"Console Tools";
  draw_controller_footer({{L'A', in_sub ? L"Select / Toggle" : L"Run Selected Tool"},
                          {L'X', L"Scroll Log Up"},
                          {L'Y', L"Scroll Log Down"},
                          {L'B', in_sub ? L"Back" : L"Back to Home"}});
}

// ============================================================================
// SCREEN 5: SETTINGS (2-Column Xbox Console Settings Menu)
// ============================================================================
#include "dashboard_motion_panel.inl"

void draw_settings_screen() {
  if (motion::session.editing) {
    draw_motion_panel();
    return;
  }
  const float pad_x = sx(44.0f);
  const float top_y = sy(108.0f);
  const float full_w = g_w - 2.0f * pad_x;
  const float full_h = g_h - top_y - sy(54.0f);
  const float gap = sx(18.0f);

  const float left_w = full_w * 0.25f;
  const float right_x = pad_x + left_w + gap;
  const float right_w = full_w - left_w - gap;

  // Left Summary Rail
  draw_surface(pad_x, top_y, left_w, full_h, 24.0f);
  text_out(g_f_h2, pad_x + sx(22.0f), top_y + sy(22.0f), left_w - sx(44.0f),
           sy(34.0f), L"System Settings", g_br_white);
  text_out(g_f_small, pad_x + sx(22.0f), top_y + sy(58.0f), left_w - sx(44.0f),
           sy(42.0f), L"Tiramisu UWP Runtime & Xbox Dev Mode Config", g_br_dim);

  const int section = selected_settings_section();
  for (int i = 0; i < static_cast<int>(std::size(k_settings_sections)); ++i) {
    const float x = pad_x + sx(18.0f);
    const float y = top_y + sy(116.0f + 48.0f * i);
    const float w = left_w - sx(36.0f);
    if (i == section) draw_primary_control(x, y, w, sy(40.0f));
    else fill_rrect(x, y, w, sy(40.0f), sy(20.0f),
                    ptr_in(x, y, w, sy(40.0f)) ? g_br_glass2 : g_br_pill_bg);
    text_out_line(g_f_body, x + sx(16.0f), y, w - sx(32.0f), sy(40.0f),
                  k_settings_sections[i].title, i == section ? g_br_ink : g_br_white,
                  DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  }

  const float rbtn_y = top_y + full_h - sy(144.0f);
  const bool rhov = ptr_in(pad_x + sx(18.0f), rbtn_y, left_w - sx(36.0f), sy(40.0f));
  fill_rrect(pad_x + sx(18.0f), rbtn_y, left_w - sx(36.0f), sy(40.0f),
             sy(20.0f), g_br_glass2);
  stroke_rrect(pad_x + sx(18.0f), rbtn_y, left_w - sx(36.0f), sy(40.0f),
               sy(20.0f), rhov ? g_br_white : g_br_border_hi, sc(1.0f));
  if (g_controller_active) {
    draw_xbox_btn(pad_x + sx(40.0f), rbtn_y + sy(20.0f), sc(10.0f), L'Y',
                  g_br_xbox_y, true);
  }
  text_out(g_f_small, pad_x + sx(g_controller_active ? 54.0f : 18.0f), rbtn_y,
           left_w - sx(g_controller_active ? 72.0f : 36.0f), sy(40.0f),
           L"Reset Defaults", g_br_white, DWRITE_TEXT_ALIGNMENT_CENTER,
           DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

  text_out(g_f_small, pad_x + sx(22.0f), top_y + full_h - sy(92.0f),
           left_w - sx(44.0f), sy(72.0f),
           g_sysinfo.empty() ? L"Xbox Series X|S Dev Mode\nChanges save automatically."
                             : (g_sysinfo + L"\nChanges save automatically.").c_str(),
           g_br_dim);

  // Right Settings Rows Card
  draw_surface(right_x, top_y, right_w, full_h, 24.0f);
  if (g_set_rows.empty()) {
    text_out(g_f_body, right_x + sx(26.0f), top_y + sy(26.0f),
             right_w - sx(52.0f), sy(40.0f), L"Loading settings...", g_br_dim);
    return;
  }

  const auto& group = k_settings_sections[section];
  text_out_line(g_f_nav, right_x + sx(24.0f), top_y + sy(18.0f),
                right_w - sx(48.0f), sy(28.0f), group.title, g_br_white);
  text_out(g_f_small, right_x + sx(24.0f), top_y + sy(52.0f),
           right_w - sx(48.0f), sy(28.0f), group.description, g_br_dim);
  const float row_h = sy(58.0f);
  int slot = 0;
  for (int i : group.rows) {
    if (i >= static_cast<int>(g_set_rows.size())) continue;
    const float ry = top_y + sy(90.0f) + slot++ * row_h;
    const float rx = right_x + sx(20.0f);
    const float rw = right_w - sx(40.0f);
    const bool sel = (i == g_set_selected);
    const bool hov = !sel && ptr_in(rx, ry, rw, row_h - sy(6.0f));

    if (sel) {
      fill_rrect(rx, ry, rw, row_h - sy(6.0f), sc(14.0f), g_br_glass2);
      stroke_rrect(rx, ry, rw, row_h - sy(6.0f), sc(14.0f), g_br_white, sc(1.8f));
    } else if (hov) {
      fill_rrect(rx, ry, rw, row_h - sy(6.0f), sc(14.0f), g_br_pill_bg);
      stroke_rrect(rx, ry, rw, row_h - sy(6.0f), sc(14.0f), g_br_border_hi, sc(1.0f));
    }

    text_out_line(g_f_body, rx + sx(18.0f), ry, rw - sx(232.0f), row_h - sy(6.0f),
                  g_set_rows[i].label, sel ? g_br_white : g_br_sub,
                  DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    const float val_w = sx(188.0f);
    const float val_h = sy(32.0f);
    const float vx = rx + rw - val_w - sx(16.0f);
    const float vy = ry + (row_h - sy(6.0f) - val_h) * 0.5f;
    std::wstring disp_val = g_set_rows[i].value;
    if (g_set_rows[i].is_bool) {
      const bool on = (wcscmp(g_set_rows[i].value, L"1") == 0 ||
                       wcscmp(g_set_rows[i].value, L"ON") == 0);
      disp_val = on ? L"ON" : L"OFF";
    }
    const bool is_on = (disp_val == L"ON");
    if (sel && (g_set_rows[i].is_int || g_set_rows[i].is_choice)) {
      disp_val = L"◀  " + disp_val + L"  ▶";
    }
    if (is_on || sel) {
      draw_primary_control(vx, vy, val_w, val_h);
      text_out_line(g_f_small, vx + sx(8.0f), vy, val_w - sx(16.0f), val_h,
                    disp_val.c_str(), g_br_ink,
                    DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    } else {
      fill_rrect(vx, vy, val_w, val_h, val_h * 0.5f, g_br_pill_bg);
      text_out_line(g_f_small, vx + sx(8.0f), vy, val_w - sx(16.0f), val_h,
                    disp_val.c_str(), g_br_sub,
                    DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
  }

  if (g_set_selected >= 0 &&
      g_set_selected < static_cast<int>(std::size(k_setting_help))) {
    const float help_y = top_y + sy(104.0f) + slot * row_h;
    text_out(g_f_small, right_x + sx(24.0f), help_y,
             right_w - sx(48.0f), sy(64.0f), k_setting_help[g_set_selected], g_br_accent);
  }

  draw_controller_footer({{L'A', g_set_selected == k_feedback_setting_row ? L"Open" : L"Change setting"},
                          {L'X', L"Next section"},
                          {L'Y', L"Reset defaults"}, {L'B', L"Back"}});

}

#include "dashboard_feedback.inl"

// ============================================================================
// IN-GAME STEAM COMMUNITY & QUICK OVERLAY
// ============================================================================
void draw_quick_menu() {
  const float pw = sx(1040.0f);
  const float ph = sy(630.0f);
  const float px = (g_w - pw) * 0.5f;
  const float py = (g_h - ph) * 0.5f;

  // Dim backdrop over frozen game frame
  ID2D1SolidColorBrush* dim = nullptr;
  g_ctx->CreateSolidColorBrush(D2D1::ColorF(0.03f, 0.03f, 0.05f, 0.72f), &dim);
  if (dim) {
    g_ctx->FillRectangle(D2D1::RectF(0, 0, g_w, g_h), dim);
    dim->Release();
  }

  draw_surface(px, py, pw, ph, 26.0f, false);
  stroke_rrect(px, py, pw, ph, sc(26.0f), g_br_accent, sc(1.6f));

  // Header
  text_out(g_f_h2, px + sx(28.0f), py + sy(22.0f), pw * 0.55f, sy(34.0f),
           L"TIRAMISU IN-GAME OVERLAY", g_br_white);
  wchar_t acct_buf[160];
  if (g_steam_signed_in) {
    swprintf(acct_buf, 160, L"%s (SteamID %llu)  ·  In-Game",
             g_steam_persona.empty() ? L"Steam User" : g_steam_persona.c_str(),
             (unsigned long long)g_steam_id64);
  } else {
    swprintf(acct_buf, 160, L"Xbox Dev Mode Session  ·  In-Game");
  }
  text_out(g_f_small, px + sx(28.0f), py + sy(56.0f), pw * 0.55f, sy(22.0f),
           acct_buf, g_br_accent);

  const float fps_val = g_fps > 0.5f ? g_fps : 60.0f;
  wchar_t perf[96];
  swprintf(perf, 96, L"%.1f FPS  ·  %.1f ms", fps_val, 1000.0f / fps_val);
  text_out(g_f_nav, px + pw - sx(280.0f), py + sy(28.0f), sx(250.0f), sy(30.0f),
           perf, g_br_accent, DWRITE_TEXT_ALIGNMENT_TRAILING);

  g_ctx->DrawLine({px + sx(24.0f), py + sy(90.0f)},
                  {px + pw - sx(24.0f), py + sy(90.0f)}, g_br_border, sc(1.0f));

  const float col_y = py + sy(108.0f);
  const float col_h = ph - sy(172.0f);
  const float left_w = pw * 0.39f;
  const float right_x = px + left_w + sx(36.0f);
  const float right_w = pw - left_w - sx(60.0f);

  int online_friends = 0;
  for (const auto& f : g_steam_friends)
    if (f.state > 0 || !f.game_name.empty()) ++online_friends;
  int ach_unlocked = 0;
  for (const auto& a : g_steam_achs)
    if (a.achieved) ++ach_unlocked;

  wchar_t flab[64], alab[64], nlab[64];
  swprintf(flab, 64, L"Friends (%d Online)", online_friends);
  swprintf(alab, 64, L"Achievements (%d/%zu)", ach_unlocked, g_steam_achs.size());
  swprintf(nlab, 64, L"Steam Notifications (%zu)", g_social_notifications.size());
  const wchar_t* nav_items[6] = {
      L"▶  Resume Game", flab, alab, L"Toggle Pad-as-Mouse",
      nlab, L"⏏  Exit to Dashboard"};

  const float row_h = sy(56.0f);
  for (int i = 0; i < 6; ++i) {
    const float ry = col_y + i * row_h;
    const bool sel = (i == g_qm_selected);
    if (sel) {
      draw_primary_control(px + sx(24.0f), ry, left_w - sx(12.0f), row_h - sy(8.0f));
      text_out(g_f_body, px + sx(44.0f), ry, left_w - sx(48.0f), row_h - sy(8.0f),
               nav_items[i], g_br_ink, DWRITE_TEXT_ALIGNMENT_LEADING,
               DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    } else {
      fill_rrect(px + sx(24.0f), ry, left_w - sx(12.0f), row_h - sy(8.0f),
                 (row_h - sy(8.0f)) * 0.5f, g_br_pill_bg);
      text_out(g_f_body, px + sx(44.0f), ry, left_w - sx(48.0f), row_h - sy(8.0f),
               nav_items[i], g_br_sub, DWRITE_TEXT_ALIGNMENT_LEADING,
               DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
  }

  // Right Column: Live Friends & Achievements
  draw_surface(right_x, col_y, right_w, col_h, 20.0f);
  text_out(g_f_small, right_x + sx(20.0f), col_y + sy(16.0f), right_w - sx(40.0f),
           sy(24.0f), g_qm_selected == 4 ? L"STEAM NOTIFICATIONS" : L"STEAM FRIENDS",
           g_br_accent);
  float fy = col_y + sy(48.0f);
  if (g_qm_selected == 4) {
    if (g_social_notifications.empty()) {
      const auto* label = g_steam_signed_in ? L"No new Steam notifications."
                                            : L"Link your Steam account on the Steam tab.";
      text_out(g_f_small, right_x+sx(20), fy, right_w-sx(40), sy(44), label, g_br_dim);
    }
    for (size_t i=0; i<g_social_notifications.size() && i<5; ++i)
      text_out_line(g_f_small, right_x+sx(20), fy+sy(32)*i, right_w-sx(40), sy(28),
                    g_social_notifications[i].c_str(),g_br_white,DWRITE_TEXT_ALIGNMENT_LEADING,
                    DWRITE_PARAGRAPH_ALIGNMENT_CENTER,true);
  } else if (g_steam_friends.empty()) {
    text_out(g_f_small, right_x + sx(20.0f), fy, right_w - sx(40.0f), sy(48.0f),
             g_steam_signed_in ? L"No Steam friends currently online."
                               : L"Sign in on the Steam tab to view your friends here.",
             g_br_dim);
    fy += sy(56.0f);
  } else {
    for (size_t i = 0; i < g_steam_friends.size() && i < 5; ++i) {
      const auto& fr = g_steam_friends[i];
      wchar_t fb[160];
      if (!fr.game_name.empty())
        swprintf(fb, 160, L"●  %s — Playing %s", fr.persona.c_str(), fr.game_name.c_str());
      else if (fr.state > 0)
        swprintf(fb, 160, L"●  %s — Online", fr.persona.c_str());
      else
        swprintf(fb, 160, L"○  %s — Offline", fr.persona.c_str());
      text_out(g_f_small, right_x + sx(20.0f), fy, right_w - sx(40.0f), sy(28.0f),
               fb, (!fr.game_name.empty() || fr.state > 0) ? g_br_white : g_br_dim);
      fy += sy(32.0f);
    }
  }

  const float ay = col_y + col_h - sy(140.0f);
  g_ctx->DrawLine({right_x + sx(20.0f), ay - sy(10.0f)},
                  {right_x + right_w - sx(20.0f), ay - sy(10.0f)}, g_br_border, sc(1.0f));
  wchar_t ah[96];
  if (g_steam_achs.empty())
    swprintf(ah, 96, L"ACHIEVEMENTS (NONE FOR ACTIVE SESSION)");
  else
    swprintf(ah, 96, L"ACHIEVEMENTS (%d / %zu UNLOCKED)", ach_unlocked,
             g_steam_achs.size());
  text_out(g_f_small, right_x + sx(20.0f), ay, right_w - sx(40.0f), sy(24.0f),
           ah, g_br_accent);
  for (size_t i = 0; i < g_steam_achs.size() && i < 2; ++i) {
    const auto& a = g_steam_achs[i];
    wchar_t ab[160];
    swprintf(ab, 160, a.achieved ? L"★  %s (Unlocked)" : L"☆  %s (Locked)",
             a.name.c_str());
    text_out(g_f_small, right_x + sx(20.0f), ay + sy(32.0f) + i * sy(28.0f),
             right_w - sx(40.0f), sy(26.0f), ab,
             a.achieved ? g_br_white : g_br_dim);
  }

  // Footer
  text_out(g_f_small, px + sx(28.0f), py + ph - sy(44.0f), pw - sx(56.0f),
           sy(28.0f),
           g_controller_active
               ? L"D-Pad: Navigate   ·   (A) Select   ·   (B) Resume   ·   Back+Start: Exit Game"
               : L"Up/Down: Navigate   ·   Enter: Select   ·   Esc: Resume Game",
           g_br_dim);
}

struct telemetry_modal_layout {
  float px, py, pw, ph;
  float btn_y, btn_w, btn_h;
  float opt_in_x, opt_out_x;
};

telemetry_modal_layout get_telemetry_modal_layout() {
  telemetry_modal_layout l{};
  l.pw = sx(1000.0f);
  l.ph = sy(680.0f);
  l.px = (g_w - l.pw) * 0.5f;
  l.py = (g_h - l.ph) * 0.5f;
  l.btn_w = sx(220.0f);
  l.btn_h = sy(48.0f);
  const float gap = sx(28.0f);
  const float total_w = 2.0f * l.btn_w + gap;
  l.opt_in_x = l.px + (l.pw - total_w) * 0.5f;
  l.opt_out_x = l.opt_in_x + l.btn_w + gap;
  l.btn_y = l.py + l.ph - l.btn_h - sy(44.0f);
  return l;
}

void draw_telemetry_modal() {
  ID2D1SolidColorBrush* dim = nullptr;
  g_ctx->CreateSolidColorBrush(D2D1::ColorF(0.02f, 0.025f, 0.04f, 0.80f), &dim);
  if (dim) {
    g_ctx->FillRectangle(D2D1::RectF(0, 0, g_w, g_h), dim);
    dim->Release();
  }

  const telemetry_modal_layout l = get_telemetry_modal_layout();
  draw_surface(l.px, l.py, l.pw, l.ph, 26.0f, false);
  stroke_rrect(l.px, l.py, l.pw, l.ph, sc(26.0f), g_br_accent, sc(1.6f));

  const float pad_x = sx(36.0f);
  const float text_x = l.px + pad_x;
  const float text_w = l.pw - 2.0f * pad_x;

  text_out(g_f_h2, text_x, l.py + sy(24.0f), text_w, sy(34.0f),
           L"Welcome to Tiramisu", g_br_white);
  g_ctx->DrawLine({text_x, l.py + sy(66.0f)},
                  {l.px + l.pw - pad_x, l.py + sy(66.0f)},
                  g_br_border, sc(1.0f));

  struct modal_section {
    const wchar_t* header;
    const wchar_t* body;
    bool is_bullets;
  };
  static constexpr const wchar_t* k_intro =
      L"Tiramisu is pre-alpha. It runs real PC games on your Xbox by translating "
      L"Windows as they run \u2014 and it can only learn to run more games by "
      L"seeing exactly where they break.";
  static constexpr modal_section k_sections[] = {
      {L"WHY THIS IS NEEDED",
       L"Every game uses Windows differently, and we can't test them all. When a "
       L"game crashes or won't start on your console, that failure points straight "
       L"at the piece Tiramisu is missing. Your reports are how those pieces get "
       L"found \u2014 and fixed for everyone.",
       false},
      {L"WHAT'S SENT \u2014 ONLY IF YOU OPT IN",
       L"  \u2022  The game name, and how far its launch got\n"
       L"  \u2022  The crash code, where it crashed, and a short backtrace\n"
       L"  \u2022  Windows, graphics, and audio functions the game needed that Tiramisu doesn't have yet\n"
       L"  \u2022  Imports and libraries that failed to load, and graphics errors\n"
       L"  \u2022  Your console model (Series X / S, One X / S, One), OS build, and the Tiramisu settings in use\n"
       L"  \u2022  How long the game ran, and memory use at the time",
       true},
      {L"WHAT'S NEVER SENT",
       L"  \u2022  No gamertag, account, or console serial \u2014 nothing that identifies you\n"
       L"  \u2022  No game files, saves, screenshots, or full logs\n"
       L"  \u2022  Every report carries a random ID the app made up \u2014 it is not tied to you or your console",
       true},
      {L"YOU'RE IN CONTROL",
       L"Choose now and this screen never appears again. You can turn reporting on "
       L"or off at any time in Settings \u2014 on this console or in the web dashboard. "
       L"Turning it off also deletes any reports still waiting to be sent.",
       false},
  };

  const float body_top = l.py + sy(80.0f);
  const float body_max_y = l.btn_y - sy(14.0f);
  const float avail_h = std::max(0.0f, body_max_y - body_top);

  auto measure_total_h = [&](IDWriteTextFormat* prose_fmt,
                             IDWriteTextFormat* bullet_fmt, float sec_gap,
                             float hdr_gap) -> float {
    float total = measure_text_height(prose_fmt, k_intro, text_w);
    for (const auto& s : k_sections) {
      total += sec_gap;
      total += measure_text_height(g_f_small, s.header, text_w);
      total += hdr_gap;
      total += measure_text_height(s.is_bullets ? bullet_fmt : prose_fmt,
                                   s.body, text_w);
    }
    return total;
  };

  IDWriteTextFormat* prose_fmt = g_f_body;
  IDWriteTextFormat* bullet_fmt = g_f_body;
  float sec_gap = sy(12.0f);
  float hdr_gap = sy(3.0f);
  if (measure_total_h(prose_fmt, bullet_fmt, sec_gap, hdr_gap) > avail_h) {
    bullet_fmt = g_f_small;
  }
  if (measure_total_h(prose_fmt, bullet_fmt, sec_gap, hdr_gap) > avail_h) {
    sec_gap = sy(8.0f);
    hdr_gap = sy(2.0f);
  }
  if (measure_total_h(prose_fmt, bullet_fmt, sec_gap, hdr_gap) > avail_h) {
    prose_fmt = g_f_small;
  }

  float y = body_top;
  const float intro_h = measure_text_height(prose_fmt, k_intro, text_w);
  text_out(prose_fmt, text_x, y, text_w,
           std::min(intro_h + sc(2.0f), std::max(0.0f, body_max_y - y)),
           k_intro, g_br_sub);
  y += intro_h + sec_gap;

  for (const auto& s : k_sections) {
    const float hdr_h = measure_text_height(g_f_small, s.header, text_w);
    text_out(g_f_small, text_x, y, text_w,
             std::min(hdr_h + sc(2.0f), std::max(0.0f, body_max_y - y)),
             s.header, g_br_accent);
    y += hdr_h + hdr_gap;

    IDWriteTextFormat* blk_fmt = s.is_bullets ? bullet_fmt : prose_fmt;
    const float blk_h = measure_text_height(blk_fmt, s.body, text_w);
    text_out(blk_fmt, text_x, y, text_w,
             std::min(blk_h + sc(2.0f), std::max(0.0f, body_max_y - y)),
             s.body, g_br_sub);
    y += blk_h + sec_gap;
  }

  auto draw_btn = [&](float bx, const wchar_t* label, int idx) {
    const bool hov = ptr_in(bx, l.btn_y, l.btn_w, l.btn_h);
    const bool sel = (g_telemetry_modal_sel == idx) || hov;
    if (sel) {
      draw_primary_control(bx, l.btn_y, l.btn_w, l.btn_h);
      text_out_line(g_f_body, bx + sx(10.0f), l.btn_y, l.btn_w - sx(20.0f), l.btn_h,
                    label, g_br_ink, DWRITE_TEXT_ALIGNMENT_CENTER,
                    DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    } else {
      fill_rrect(bx, l.btn_y, l.btn_w, l.btn_h, l.btn_h * 0.5f, g_br_glass2);
      stroke_rrect(bx, l.btn_y, l.btn_w, l.btn_h, l.btn_h * 0.5f,
                   g_br_border_hi, sc(1.2f));
      text_out_line(g_f_body, bx + sx(10.0f), l.btn_y, l.btn_w - sx(20.0f), l.btn_h,
                    label, g_br_white, DWRITE_TEXT_ALIGNMENT_CENTER,
                    DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
  };
  draw_btn(l.opt_in_x, L"Opt in", 0);
  draw_btn(l.opt_out_x, L"No thanks", 1);

  text_out(g_f_small, text_x, l.py + l.ph - sy(34.0f), text_w, sy(24.0f),
           g_controller_active
               ? L"D-Pad Left/Right: Choose   \u00b7   (A) Confirm"
               : L"Left/Right: Choose   \u00b7   Enter: Confirm",
           g_br_dim, DWRITE_TEXT_ALIGNMENT_CENTER,
           DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

struct update_modal_layout {
  float px, py, pw, ph;
  float btn_x, btn_y, btn_w, btn_h;
  float dl_x, dl_w;
  float qr_x, qr_y, qr_size;
};

update_modal_layout get_update_modal_layout() {
  update_modal_layout l{};
  l.pw = sx(1000.0f);
  l.ph = sy(680.0f);
  l.px = (g_w - l.pw) * 0.5f;
  l.py = (g_h - l.ph) * 0.5f;
  l.btn_w = sx(220.0f);
  l.btn_h = sy(48.0f);
  l.dl_w = sx(340.0f);
  const float row_w = l.dl_w + sx(16.0f) + l.btn_w;
  l.dl_x = l.px + (l.pw - row_w) * 0.5f;
  l.btn_x = l.dl_x + l.dl_w + sx(16.0f);
  l.btn_y = l.py + l.ph - l.btn_h - sy(44.0f);
  l.qr_size = sy(250.0f);
  l.qr_x = l.px + l.pw - sx(36.0f) - l.qr_size;
  l.qr_y = l.py + sy(118.0f);
  return l;
}

void draw_update_modal() {
  ID2D1SolidColorBrush* dim = nullptr;
  g_ctx->CreateSolidColorBrush(D2D1::ColorF(0.02f, 0.025f, 0.04f, 0.80f), &dim);
  if (dim) {
    g_ctx->FillRectangle(D2D1::RectF(0, 0, g_w, g_h), dim);
    dim->Release();
  }

  const update_modal_layout l = get_update_modal_layout();
  // On-console download state for THIS release (a state left over from
  // an older version does not apply to this popup).
  const update_download_status dst = update_download_get_status();
  const update_download_state dstate =
      (dst.version == g_update_info.version) ? dst.state
                                             : update_download_state::idle;
  draw_surface(l.px, l.py, l.pw, l.ph, 26.0f, false);
  stroke_rrect(l.px, l.py, l.pw, l.ph, sc(26.0f), g_br_accent, sc(1.6f));

  const float pad_x = sx(36.0f);
  const float text_x = l.px + pad_x;
  const float text_w = l.pw - 2.0f * pad_x;

  std::wstring title = L"A new version of Tiramisu is out";
  if (!g_update_info.name.empty()) {
    title = utf8_to_wstring(g_update_info.name);
  } else if (!g_update_info.tag.empty()) {
    title += L": " + utf8_to_wstring(g_update_info.tag);
  }
  text_out(g_f_h2, text_x, l.py + sy(24.0f), text_w, sy(34.0f), title.c_str(),
           g_br_white);
  if (!g_update_info.name.empty() && !g_update_info.tag.empty()) {
    const std::wstring sub = L"Version " + utf8_to_wstring(g_update_info.tag);
    text_out(g_f_small, text_x, l.py + sy(62.0f), text_w, sy(22.0f),
             sub.c_str(), g_br_accent);
  }
  g_ctx->DrawLine({text_x, l.py + sy(94.0f)},
                  {l.px + l.pw - pad_x, l.py + sy(94.0f)}, g_br_border,
                  sc(1.0f));

  // Release notes (plain text) on the left; QR to the release page right.
  const float body_y = l.py + sy(112.0f);
  const float body_h = std::max(0.0f, l.btn_y - sy(14.0f) - body_y);
  const float body_w = (l.qr_x - sx(28.0f)) - text_x;
  const std::wstring notes =
      utf8_to_wstring(update_notes_plain(g_update_info.body, 1500));
  if (!notes.empty()) {
    text_out(g_f_body, text_x, body_y, body_w, body_h, notes.c_str(),
             g_br_sub);
  }

  const bool dl_ready = dstate == update_download_state::ready;
  const std::string qr_target =
      dl_ready ? (webxfer_url() + "/update") : g_update_info.html_url;
  if (!qr_target.empty()) {
    draw_qr_for_text(qr_target, l.qr_x, l.qr_y, l.qr_size);
    text_out(g_f_body, l.qr_x, l.qr_y + l.qr_size + sy(10.0f), l.qr_size,
             sy(26.0f),
             dl_ready ? L"Install from your phone" : L"Get the update",
             g_br_accent, DWRITE_TEXT_ALIGNMENT_CENTER,
             DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    text_out(g_f_small, l.qr_x, l.qr_y + l.qr_size + sy(38.0f), l.qr_size,
             sy(22.0f),
             dl_ready ? L"Scan to download the update file"
                      : L"Scan to open the release page",
             g_br_dim, DWRITE_TEXT_ALIGNMENT_CENTER,
             DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  }

  // Download status line, above the buttons.
  if (dstate == update_download_state::downloading) {
    const int pct = dst.total > 0 ? (int)(100 * dst.done / dst.total) : 0;
    wchar_t sbuf[96];
    swprintf(sbuf, 96, L"Downloading the update on this console... %d%%",
             pct);
    text_out(g_f_small, text_x, l.btn_y - sy(32.0f), text_w, sy(22.0f),
             sbuf, g_br_accent, DWRITE_TEXT_ALIGNMENT_CENTER,
             DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  } else if (dl_ready) {
    text_out(g_f_small, text_x, l.btn_y - sy(32.0f), text_w, sy(22.0f),
             L"Update downloaded to this console. Scan the code to "
             L"install it.",
             g_br_accent, DWRITE_TEXT_ALIGNMENT_CENTER,
             DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  } else if (dstate == update_download_state::error) {
    text_out(g_f_small, text_x, l.btn_y - sy(32.0f), text_w, sy(22.0f),
             L"Download failed. Check the connection and try again.",
             g_br_dim, DWRITE_TEXT_ALIGNMENT_CENTER,
             DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  }

  const wchar_t* dl_label = L"Download on this console";
  if (dstate == update_download_state::downloading)
    dl_label = L"Downloading...";
  if (dl_ready) dl_label = L"Done";
  auto draw_btn = [&](float bx, float bw, const wchar_t* label, int idx) {
    const bool hov = ptr_in(bx, l.btn_y, bw, l.btn_h);
    const bool sel = (g_update_modal_sel == idx) || hov;
    if (sel) {
      draw_primary_control(bx, l.btn_y, bw, l.btn_h);
      text_out_line(g_f_body, bx + sx(10.0f), l.btn_y, bw - sx(20.0f),
                    l.btn_h, label, g_br_ink, DWRITE_TEXT_ALIGNMENT_CENTER,
                    DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    } else {
      fill_rrect(bx, l.btn_y, bw, l.btn_h, l.btn_h * 0.5f, g_br_glass2);
      stroke_rrect(bx, l.btn_y, bw, l.btn_h, l.btn_h * 0.5f,
                   g_br_border_hi, sc(1.2f));
      text_out_line(g_f_body, bx + sx(10.0f), l.btn_y, bw - sx(20.0f),
                    l.btn_h, label, g_br_white,
                    DWRITE_TEXT_ALIGNMENT_CENTER,
                    DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
  };
  draw_btn(l.dl_x, l.dl_w, dl_label, 0);
  draw_btn(l.btn_x, l.btn_w, L"Later", 1);

  text_out(g_f_small, text_x, l.py + l.ph - sy(34.0f), text_w, sy(24.0f),
           g_controller_active
               ? L"Left/Right: Choose   \u00b7   (A) Confirm   \u00b7   "
                 L"(B) Back"
               : L"Left/Right: Choose   \u00b7   Enter: Confirm   \u00b7   "
                 L"Esc: Later",
           g_br_dim, DWRITE_TEXT_ALIGNMENT_CENTER,
           DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

void draw_sysinfo_overlay() {
  if (g_sysinfo.empty()) return;
  const float w = sx(360.0f);
  const float h = sy(26.0f);
  const float x = g_w - sx(44.0f) - w;
  const float y = g_h - sy(38.0f);
  fill_rrect(x, y, w, h, h * 0.5f, g_br_glass);
  stroke_rrect(x, y, w, h, h * 0.5f, g_br_border, sc(1.0f));
  text_out(g_f_small, x + sx(12.0f), y, w - sx(24.0f), h, g_sysinfo.c_str(),
           g_br_sub, DWRITE_TEXT_ALIGNMENT_CENTER,
           DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

void draw_toast_overlay() {
  std::wstring msg;
  float ttl = 0.0f;
  {
    std::lock_guard<std::mutex> lk(g_toast_mu);
    if (g_toast_ttl <= 0.0f || g_toast_msg.empty()) return;
    msg = g_toast_msg;
    ttl = g_toast_ttl;
  }
  const float alpha = std::clamp(ttl / 0.45f, 0.0f, 1.0f);
  const float tw = sx(480.0f);
  const float th = sy(42.0f);
  const float tx = (g_w - tw) * 0.5f;
  const float ty = sy(94.0f);
  ID2D1SolidColorBrush* bg = nullptr;
  ID2D1SolidColorBrush* bd = nullptr;
  ID2D1SolidColorBrush* fg = nullptr;
  g_ctx->CreateSolidColorBrush(D2D1::ColorF(0.11f, 0.10f, 0.13f, 0.94f * alpha), &bg);
  g_ctx->CreateSolidColorBrush(D2D1::ColorF(0.796f, 0.729f, 0.710f, 0.85f * alpha), &bd);
  g_ctx->CreateSolidColorBrush(D2D1::ColorF(0.97f, 0.96f, 0.96f, alpha), &fg);
  if (bg && bd && fg) {
    fill_rrect(tx, ty, tw, th, th * 0.5f, bg);
    stroke_rrect(tx, ty, tw, th, th * 0.5f, bd, sc(1.4f));
    text_out(g_f_small, tx + sx(18.0f), ty, tw - sx(36.0f), th,
             msg.c_str(), fg, DWRITE_TEXT_ALIGNMENT_CENTER,
             DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  }
  if (bg) bg->Release();
  if (bd) bd->Release();
  if (fg) fg->Release();
}

// ============================================================================
// PERSISTENT FAILED-LAUNCH CARD (Home + Library)
// ============================================================================

struct launch_failure_layout {
  float x, y, w, h;
  float close_x, close_y, close_s;
  float retry_x, retry_y, retry_w, retry_h;
  float log_x, log_y, log_w, log_h;
};

launch_failure_layout get_launch_failure_layout() {
  launch_failure_layout l{};
  l.w = std::min(sx(880.0f), g_w - 2.0f * sx(44.0f));
  l.h = sy(238.0f);
  l.x = (g_w - l.w) * 0.5f;
  // Sit just above the controller hint footer, clear of the shelf rows.
  l.y = g_h - sy(54.0f) - l.h - sy(16.0f);
  l.close_s = sc(30.0f);
  l.close_x = l.x + l.w - l.close_s - sc(16.0f);
  l.close_y = l.y + sc(16.0f);
  l.retry_w = sx(150.0f);
  l.retry_h = sy(40.0f);
  l.retry_x = l.x + sx(30.0f);
  l.retry_y = l.y + l.h - sy(54.0f);
  l.log_w = sx(160.0f);
  l.log_h = l.retry_h;
  l.log_x = l.retry_x + l.retry_w + sx(14.0f);
  l.log_y = l.retry_y;
  return l;
}

bool launch_failure_card_on_screen() {
  return g_launch_card.visible && (g_screen == UI_SHELF || g_screen == UI_LIBRARY);
}

void draw_launch_failure_card() {
  if (!launch_failure_card_on_screen() || !g_ctx) return;
  const launch_failure_layout l = get_launch_failure_layout();
  launch_failure f;
  f.game = g_launch_card.game;
  f.detail = g_launch_card.detail;
  f.code = g_launch_card.code;
  f.host_fault = g_launch_card.host_fault;

  const std::wstring game = utf8_to_wstring(f.game);
  const std::wstring what = utf8_to_wstring(launch_failure_explanation(f));
  const std::wstring advice = utf8_to_wstring(launch_failure_advice(f));
  const std::wstring code_line = utf8_to_wstring(launch_failure_code_line(f));
  const std::wstring support = utf8_to_wstring(g_launch_card.support_why);

  winrt::com_ptr<ID2D1SolidColorBrush> danger;
  g_ctx->CreateSolidColorBrush(D2D1::ColorF(0.898f, 0.282f, 0.302f, 1.0f),
                               danger.put());

  fill_rrect(l.x + sc(4.0f), l.y + sc(10.0f), l.w, l.h, sc(18.0f), g_br_shadow);
  draw_surface(l.x, l.y, l.w, l.h, 18.0f, false);
  if (danger)
    fill_rrect(l.x + sc(2.0f), l.y + sc(16.0f), sc(5.0f), l.h - sc(32.0f),
               sc(2.5f), danger.get());

  const float tx = l.x + sx(30.0f);
  const float tw = l.w - sx(30.0f) - sx(62.0f);
  text_out_line(g_f_small, tx, l.y + sy(14.0f), tw, sy(20.0f),
                L"LAUNCH FAILED", danger ? danger.get() : g_br_sub);
  text_out_line(g_f_h2, tx, l.y + sy(34.0f), tw, sy(34.0f),
                game.empty() ? L"This game" : game.c_str(), g_br_white,
                DWRITE_TEXT_ALIGNMENT_LEADING,
                DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
  text_out(g_f_body, tx, l.y + sy(76.0f), tw, sy(28.0f), what.c_str(), g_br_white,
           DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  text_out_line(g_f_small, tx, l.y + sy(108.0f), tw, sy(24.0f), advice.c_str(),
                g_br_sub);
  text_out_line(g_f_mono, tx, l.y + sy(134.0f), tw, sy(22.0f), code_line.c_str(),
                g_br_dim);
  // Supported / Probably supported / Not supported, from real evidence.
  // Fits between the code line (ends ~156) and the buttons (y+184).
  if (!support.empty())
    text_out_line(g_f_small, tx, l.y + sy(160.0f), tw, sy(22.0f),
                  support.c_str(), g_br_sub);

  draw_primary_control(l.retry_x, l.retry_y, l.retry_w, l.retry_h);
  text_out(g_f_nav, l.retry_x, l.retry_y, l.retry_w, l.retry_h, L"Retry", g_br_ink,
           DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  fill_rrect(l.log_x, l.log_y, l.log_w, l.log_h, sc(7.0f), g_br_glass2);
  stroke_rrect(l.log_x, l.log_y, l.log_w, l.log_h, sc(7.0f), g_br_border_hi, sc(1.1f));
  text_out(g_f_nav, l.log_x, l.log_y, l.log_w, l.log_h, L"View log", g_br_white,
           DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

  fill_rrect(l.close_x, l.close_y, l.close_s, l.close_s, l.close_s * 0.5f,
             g_br_pill_bg);
  text_out(g_f_small, l.close_x, l.close_y, l.close_s, l.close_s, L"×", g_br_sub,
           DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

// ============================================================================
// FULL-SCREEN LAUNCH LOADER (title + art + real stage + launching bar)
// ============================================================================

struct launch_loader_layout {
  float pad_x, content_w;
  float eyebrow_y, title_y, title_h;
  float stage_y, stage_h;
  float bar_x, bar_y, bar_w, bar_h;
  float dots_y;
  float detail_y;
  float button_y, button_h;
  float retry_x, retry_w, log_x, log_w;
  float close_x, close_y, close_s;
  float hint_y;
};

launch_loader_layout get_launch_loader_layout() {
  launch_loader_layout l{};
  l.pad_x = std::max(sx(76.0f), g_w * 0.052f);
  l.content_w = std::min(sx(820.0f), g_w - 2.0f * l.pad_x);
  l.eyebrow_y = g_h - sy(344.0f);
  l.title_y = g_h - sy(322.0f);
  l.title_h = sy(74.0f);
  l.stage_y = g_h - sy(232.0f);
  l.stage_h = sy(38.0f);
  l.bar_x = l.pad_x;
  l.bar_w = std::min(sx(640.0f), l.content_w);
  l.bar_h = std::max(sc(6.0f), sy(6.5f));
  l.bar_y = g_h - sy(182.0f);
  l.dots_y = l.bar_y + sy(24.0f);
  l.detail_y = g_h - sy(150.0f);
  l.button_h = sy(42.0f);
  l.button_y = g_h - sy(92.0f);
  l.retry_w = sx(156.0f);
  l.retry_x = l.pad_x;
  l.log_w = sx(168.0f);
  l.log_x = l.retry_x + l.retry_w + sx(14.0f);
  l.close_s = sc(32.0f);
  l.close_x = g_w - l.close_s - sx(44.0f);
  l.close_y = sy(36.0f);
  l.hint_y = g_h - sy(38.0f);
  return l;
}

// The launch loader. Drawn over the dashboard every frame of the launch, so
// the stage line and the bar move with the real stage machine; it never
// delays the launch (nothing here is on the launch thread).
void draw_launch_loader() {
  if (!g_loader.visible || !g_ctx) return;
  const launch_stage_snapshot snapshot = launch_stage_get();
  const bool failed = snapshot.state == launch_stage_state::failed;

  // Audio trigger wiring: a real transition in the stage machine is the only
  // thing that fires these (no timers, no fake events).
  const launch_cue cue = launch_cue_for(g_loader.seen, snapshot);
  if (cue == launch_cue::launch_start) ui_sfx_launch();
  else if (cue == launch_cue::stage_advance) ui_sfx_stage();
  else if (cue == launch_cue::error) ui_sfx_error();
  g_loader.seen = snapshot;

  const float dt = std::max(0.0001f, motion::delta);
  g_loader.entrance = std::min(1.0f, g_loader.entrance + dt / 0.42f);
  const float target = launch_stage_progress(snapshot);
  g_loader.shown_progress +=
      (target - g_loader.shown_progress) *
      std::min(1.0f, dt * (failed ? 9.0f : 3.2f));
  const float reveal = ease_out_quart(g_loader.entrance);
  const float art_alpha = ease_out_quart(std::clamp(g_loader.entrance / 0.7f, 0.0f, 1.0f));

  const launch_loader_layout l = get_launch_loader_layout();
  const D2D1_COLOR_F accent = g_br_accent
      ? g_br_accent->GetColor()
      : D2D1::ColorF(0.875f, 0.812f, 0.788f, 1.0f);
  winrt::com_ptr<ID2D1SolidColorBrush> danger;
  g_ctx->CreateSolidColorBrush(D2D1::ColorF(0.898f, 0.282f, 0.302f, 1.0f),
                               danger.put());
  winrt::com_ptr<ID2D1SolidColorBrush> accent_br;
  g_ctx->CreateSolidColorBrush(accent, accent_br.put());
  winrt::com_ptr<ID2D1SolidColorBrush> dim_bg;
  g_ctx->CreateSolidColorBrush(
      D2D1::ColorF(0.043f, 0.047f, 0.063f, 0.94f * reveal), dim_bg.put());

  // --- full-bleed art, dark-graded so the title always reads ----------------
  if (dim_bg)
    g_ctx->FillRectangle(D2D1::RectF(0.0f, 0.0f, g_w, g_h), dim_bg.get());
  ID2D1Bitmap* art = get_hero_bitmap(g_loader.art_key);
  if (!art) art = get_cover_bitmap(g_loader.art_key);
  if (art) {
    draw_clipped_cover(art, 0.0f, 0.0f, g_w, g_h, 0.0f, art_alpha * 0.94f);
    const D2D1_GRADIENT_STOP lr[3] = {
        {0.0f, D2D1::ColorF(0.031f, 0.035f, 0.051f, 0.93f)},
        {0.52f, D2D1::ColorF(0.031f, 0.035f, 0.051f, 0.58f)},
        {1.0f, D2D1::ColorF(0.031f, 0.035f, 0.051f, 0.10f)}};
    if (auto* b = position_gradient(g_loader_scrim_lr, lr, {0.0f, 0.0f}, {g_w, 0.0f}))
      g_ctx->FillRectangle(D2D1::RectF(0.0f, 0.0f, g_w, g_h), b);
    const D2D1_GRADIENT_STOP bt[3] = {
        {0.0f, D2D1::ColorF(0.031f, 0.035f, 0.051f, 0.94f)},
        {0.46f, D2D1::ColorF(0.031f, 0.035f, 0.051f, 0.30f)},
        {1.0f, D2D1::ColorF(0.031f, 0.035f, 0.051f, 0.02f)}};
    if (auto* b = position_gradient(g_loader_scrim_bt, bt, {0.0f, g_h}, {0.0f, 0.0f}))
      g_ctx->FillRectangle(D2D1::RectF(0.0f, 0.0f, g_w, g_h), b);
    const D2D1_GRADIENT_STOP top[2] = {
        {0.0f, D2D1::ColorF(0.031f, 0.035f, 0.051f, 0.55f)},
        {1.0f, D2D1::ColorF(0.031f, 0.035f, 0.051f, 0.0f)}};
    if (auto* b = position_gradient(g_loader_scrim_top, top, {0.0f, 0.0f},
                                    {0.0f, g_h * 0.22f}))
      g_ctx->FillRectangle(D2D1::RectF(0.0f, 0.0f, g_w, g_h * 0.22f), b);
  } else {
    // No art for this game: a clean dark panel with an accent wash, never a
    // broken image or an empty frame.
    const D2D1_GRADIENT_STOP wash[3] = {
        {0.0f, D2D1::ColorF(accent.r, accent.g, accent.b, 0.14f)},
        {0.45f, D2D1::ColorF(accent.r, accent.g, accent.b, 0.04f)},
        {1.0f, D2D1::ColorF(accent.r, accent.g, accent.b, 0.0f)}};
    if (auto* b = position_gradient(g_loader_wash, wash, {l.pad_x * 0.4f, g_h},
                                    {g_w * 0.9f, g_h * 0.35f}))
      g_ctx->FillRectangle(D2D1::RectF(0.0f, g_h * 0.35f, g_w, g_h), b);
    if (accent_br)
      fill_rrect(l.pad_x, l.eyebrow_y + sy(9.0f), sy(22.0f), std::max(sc(2.0f), sy(2.0f)),
                 sc(1.0f), accent_br.get());
  }

  // --- content: opening animation (rise + settle), title block + bar --------
  anim_scope enter(std::max(g_loader.entrance, 0.001f) * 0.42f, 0.0f, 0.42f, 0.0f,
                   sy(20.0f), 0.986f, g_w * 0.5f, g_h * 0.78f);
  if (!enter.visible) return;
  const float text_x = l.pad_x;
  const float text_w = l.content_w;

  text_out_line(g_f_small, text_x + sy(30.0f), l.eyebrow_y, text_w, sy(20.0f),
                failed ? L"LAUNCH FAILED" : L"NOW LAUNCHING",
                failed && danger ? danger.get() : accent_br ? accent_br.get() : g_br_accent);
  if (accent_br && !failed)
    fill_rrect(text_x, l.eyebrow_y + sy(9.0f), sy(22.0f), std::max(sc(2.0f), sy(2.0f)),
               sc(1.0f), accent_br.get());

  IDWriteTextFormat* title_fmt = g_f_hero;
  if (g_loader.title.size() > 16) title_fmt = g_f_hero_md;
  text_out_line(title_fmt, text_x, l.title_y, text_w, l.title_h,
                g_loader.title.c_str(), g_br_white,
                DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                true);

  // The real stage, in plain words, with a live status dot.
  const char* stage_line = failed ? launch_stage_stopped_line(snapshot.stage)
                                  : launch_stage_line(snapshot.stage);
  const std::wstring stage_text = utf8_to_wstring(stage_line);
  const float pulse = failed ? 1.0f : 0.55f + 0.45f * std::sin(g_anim_time * 5.2f);
  winrt::com_ptr<ID2D1SolidColorBrush> dot;
  if (failed && danger) {
    g_ctx->CreateSolidColorBrush(D2D1::ColorF(danger->GetColor().r, danger->GetColor().g,
                                              danger->GetColor().b, 1.0f), dot.put());
  } else {
    g_ctx->CreateSolidColorBrush(D2D1::ColorF(accent.r, accent.g, accent.b, pulse),
                                 dot.put());
  }
  if (dot) {
    const float r = sc(5.0f) * (failed ? 1.0f : 0.82f + 0.18f * pulse);
    g_ctx->FillEllipse(D2D1::Ellipse({text_x + r, l.stage_y + l.stage_h * 0.5f}, r, r),
                       dot.get());
  }
  text_out_line(g_f_h2, text_x + sy(26.0f), l.stage_y, text_w - sx(150.0f), l.stage_h,
                stage_text.c_str(), g_br_white,
                DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  wchar_t counter[40];
  if (failed) {
    swprintf(counter, 40, L"STOPPED AT STAGE %d OF %d",
             static_cast<int>(snapshot.stage) + 1, static_cast<int>(launch_stage::count));
  } else {
    swprintf(counter, 40, L"STAGE %d OF %d", static_cast<int>(snapshot.stage) + 1,
             static_cast<int>(launch_stage::count));
  }
  text_out_line(g_f_small, text_x, l.stage_y, text_w, l.stage_h, counter,
                failed && danger ? danger.get() : g_br_dim,
                DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

  // --- the LAUNCHING bar: stage boundaries, never a timer -------------------
  const float fill_w = std::clamp(g_loader.shown_progress, 0.0f, 1.0f) * l.bar_w;
  ID2D1Brush* bar_color = failed && danger ? danger.get() : accent_br ? accent_br.get() : g_br_accent;
  fill_rrect(l.bar_x, l.bar_y, l.bar_w, l.bar_h, l.bar_h * 0.5f, g_br_pill_bg);
  stroke_rrect(l.bar_x, l.bar_y, l.bar_w, l.bar_h, l.bar_h * 0.5f, g_br_border_hi,
               std::max(1.0f, sc(0.8f)));
  if (fill_w > 1.0f) {
    const D2D1_GRADIENT_STOP fill_stops[2] = {
        {0.0f, D2D1::ColorF(failed ? 0.62f : accent.r * 0.78f,
                            failed ? 0.16f : accent.g * 0.78f,
                            failed ? 0.18f : accent.b * 0.78f, 0.95f)},
        {1.0f, D2D1::ColorF(failed ? 0.898f : accent.r, failed ? 0.282f : accent.g,
                            failed ? 0.302f : accent.b, 1.0f)}};
    auto& grad = failed ? g_loader_fill_danger : g_loader_fill;
    if (auto* b = position_gradient(grad, fill_stops, {l.bar_x, l.bar_y},
                                    {l.bar_x + l.bar_w, l.bar_y}))
      fill_rrect(l.bar_x, l.bar_y, fill_w, l.bar_h, l.bar_h * 0.5f, b);
    else
      fill_rrect(l.bar_x, l.bar_y, fill_w, l.bar_h, l.bar_h * 0.5f, bar_color);
    // A soft travelling sheen says "working" without pretending to be progress.
    if (!failed && fill_w > sc(48.0f)) {
      const float sheen_w = std::min(fill_w * 0.55f, sx(96.0f));
      const float phase = std::fmod(g_anim_time * 0.55f, 1.0f);
      const float sheen_x = l.bar_x + (fill_w - sheen_w) * phase;
      const D2D1_GRADIENT_STOP sheen_stops[3] = {
          {0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f)},
          {0.5f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.55f)},
          {1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f)}};
      if (auto* b = position_gradient(g_loader_shimmer, sheen_stops,
                                      {sheen_x, l.bar_y}, {sheen_x + sheen_w, l.bar_y}))
        fill_rrect(sheen_x, l.bar_y, sheen_w, l.bar_h, l.bar_h * 0.5f, b);
    }
    // Leading cap: a small bright head on the fill.
    if (dot) {
      const float cr = l.bar_h * 0.95f;
      g_ctx->FillEllipse(D2D1::Ellipse({l.bar_x + fill_w, l.bar_y + l.bar_h * 0.5f}, cr, cr),
                         dot.get());
    }
  }
  // Stage ticks under the bar: one per real stage.
  const int stage_count = static_cast<int>(launch_stage::count);
  const int current = static_cast<int>(snapshot.stage);
  for (int i = 0; i < stage_count; ++i) {
    const float cx = l.bar_x + l.bar_w * ((static_cast<float>(i) + 0.5f) /
                                          static_cast<float>(stage_count));
    const bool done = snapshot.state == launch_stage_state::completed || i < current;
    const bool active = i == current && snapshot.state != launch_stage_state::completed;
    if (done && accent_br) {
      g_ctx->FillEllipse(D2D1::Ellipse({cx, l.dots_y}, sc(3.2f), sc(3.2f)), accent_br.get());
    } else if (active && dot) {
      g_ctx->FillEllipse(D2D1::Ellipse({cx, l.dots_y}, sc(3.8f), sc(3.8f)), dot.get());
    } else {
      g_ctx->DrawEllipse(D2D1::Ellipse({cx, l.dots_y}, sc(3.0f), sc(3.0f)),
                         g_br_border_hi, std::max(1.0f, sc(0.9f)));
    }
  }

  // --- below the bar -------------------------------------------------------
  if (failed) {
    launch_failure f;
    f.game = g_launch_card.game;
    f.detail = g_launch_card.detail;
    f.code = snapshot.code != 0 ? snapshot.code : g_launch_card.code;
    f.host_fault = g_launch_card.host_fault;
    const std::wstring what = utf8_to_wstring(launch_failure_explanation(f));
    const std::wstring advice = utf8_to_wstring(launch_failure_advice(f));
    const std::wstring code_line = utf8_to_wstring(launch_failure_code_line(f));
    text_out_line(g_f_body, text_x, l.detail_y, text_w, sy(26.0f), what.c_str(),
                  g_br_white);
    text_out_line(g_f_small, text_x, l.detail_y + sy(24.0f), text_w, sy(22.0f),
                  advice.c_str(), g_br_sub);
    text_out_line(g_f_mono, text_x, l.detail_y + sy(46.0f), text_w, sy(20.0f),
                  code_line.c_str(), g_br_dim);

    draw_primary_control(l.retry_x, l.button_y, l.retry_w, l.button_h);
    text_out(g_f_nav, l.retry_x, l.button_y, l.retry_w, l.button_h, L"Retry", g_br_ink,
             DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    fill_rrect(l.log_x, l.button_y, l.log_w, l.button_h, sc(7.0f), g_br_glass2);
    stroke_rrect(l.log_x, l.button_y, l.log_w, l.button_h, sc(7.0f), g_br_border_hi, sc(1.1f));
    text_out(g_f_nav, l.log_x, l.button_y, l.log_w, l.button_h, L"View log", g_br_white,
             DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    fill_rrect(l.close_x, l.close_y, l.close_s, l.close_s, l.close_s * 0.5f, g_br_pill_bg);
    text_out(g_f_small, l.close_x, l.close_y, l.close_s, l.close_s, L"×", g_br_sub,
             DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    // The same actions the failure card offers, reachable from the pad.
    if (g_controller_active) {
      const float br = sc(9.0f);
      draw_xbox_btn(text_x + br, l.hint_y + br * 0.5f, br, L'A', g_br_xbox_a);
      text_out_line(g_f_small, text_x + br * 2.6f, l.hint_y, text_w, sy(20.0f), L"Retry",
                    g_br_sub);
      const float x2 = text_x + sx(96.0f);
      draw_xbox_btn(x2 + br, l.hint_y + br * 0.5f, br, L'X', g_br_xbox_x);
      text_out_line(g_f_small, x2 + br * 2.6f, l.hint_y, text_w, sy(20.0f), L"View log",
                    g_br_sub);
      const float x3 = x2 + sx(158.0f);
      draw_xbox_btn(x3 + br, l.hint_y + br * 0.5f, br, L'B', g_br_xbox_b);
      text_out_line(g_f_small, x3 + br * 2.6f, l.hint_y, text_w, sy(20.0f), L"Dismiss",
                    g_br_sub);
    } else {
      text_out_line(g_f_small, text_x, l.hint_y, text_w, sy(20.0f),
                    L"A Retry    ·    X View log    ·    B Dismiss", g_br_dim);
    }
  } else {
    text_out_line(g_f_small, text_x, l.detail_y, text_w, sy(22.0f),
                  L"The game takes the screen as soon as it draws its first frame.",
                  g_br_dim);
  }

}

// ============================================================================
// CRASH REPORT VIEWER (the card's View log)
// ============================================================================

struct crash_log_layout {
  float x, y, w, h;
  float close_x, close_y, close_s;
  float body_x, body_y, body_w, body_h, row_h;
  int rows;
};

crash_log_layout get_crash_log_layout() {
  crash_log_layout l{};
  l.w = std::min(sx(1240.0f), g_w - 2.0f * sx(60.0f));
  l.h = std::min(sy(720.0f), g_h - 2.0f * sy(60.0f));
  l.x = (g_w - l.w) * 0.5f;
  l.y = (g_h - l.h) * 0.5f;
  l.close_s = sc(32.0f);
  l.close_x = l.x + l.w - l.close_s - sc(18.0f);
  l.close_y = l.y + sc(18.0f);
  l.body_x = l.x + sx(28.0f);
  l.body_y = l.y + sy(78.0f);
  l.body_w = l.w - sx(56.0f);
  l.body_h = l.h - sy(78.0f) - sy(24.0f);
  l.row_h = sy(20.0f);
  l.rows = std::max(1, static_cast<int>(l.body_h / l.row_h));
  return l;
}

void draw_crash_log() {
  if (!g_crash_log.open || !g_ctx) return;
  const crash_log_layout l = get_crash_log_layout();
  g_ctx->FillRectangle(D2D1::RectF(0.0f, 0.0f, g_w, g_h), g_br_scrim_deep);
  draw_surface(l.x, l.y, l.w, l.h, 18.0f, false);
  text_out_line(g_f_h2, l.body_x, l.y + sy(20.0f), l.w - sx(140.0f), sy(36.0f),
                g_crash_log.title.c_str(), g_br_white);
  text_out_line(g_f_small, l.body_x, l.y + sy(52.0f), l.w - sx(140.0f), sy(20.0f),
                L"B or Esc closes · scroll for more", g_br_dim);
  const int total = static_cast<int>(g_crash_log.lines.size());
  const int first = std::clamp(g_crash_log.scroll, 0, std::max(0, total - l.rows));
  for (int i = 0; i < l.rows && first + i < total; ++i) {
    text_out_line(g_f_mono, l.body_x, l.body_y + i * l.row_h, l.body_w, l.row_h,
                  g_crash_log.lines[first + i].c_str(), g_br_sub);
  }
  if (total == 0)
    text_out_line(g_f_body, l.body_x, l.body_y, l.body_w, sy(28.0f),
                  L"This crash report is empty.", g_br_dim);
  fill_rrect(l.close_x, l.close_y, l.close_s, l.close_s, l.close_s * 0.5f,
             g_br_pill_bg);
  text_out(g_f_small, l.close_x, l.close_y, l.close_s, l.close_s, L"×", g_br_white,
           DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

bool prepare_vector_cursor() {
  if (!g_factory || !g_ctx || !g_br_white || !g_br_ink) return false;
  if (!g_cursor_shape) {
    if (FAILED(g_factory->CreatePathGeometry(&g_cursor_shape))) return false;
    ID2D1GeometrySink* sink = nullptr;
    if (FAILED(g_cursor_shape->Open(&sink))) {
      g_cursor_shape->Release();
      g_cursor_shape = nullptr;
      return false;
    }
    constexpr D2D1_POINT_2F points[] = {
        {0.f, 0.f}, {0.f, 15.5f}, {4.0f, 12.0f}, {7.0f, 17.5f},
        {9.0f, 16.4f}, {6.2f, 11.2f}, {11.5f, 11.2f},
    };
    sink->BeginFigure(points[0], D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLines(points + 1, static_cast<UINT32>(std::size(points) - 1));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    const HRESULT result = sink->Close();
    sink->Release();
    if (FAILED(result)) {
      g_cursor_shape->Release();
      g_cursor_shape = nullptr;
      return false;
    }
  }
  return true;
}

void draw_vector_cursor() {
  if (!g_cursor_visible || g_ptr_x < 0 || g_ptr_y < 0 || !prepare_vector_cursor()) return;
  const float size = static_cast<float>(cursor_height(g_h)) / 18.f;
  D2D1_MATRIX_3X2_F previous;
  g_ctx->GetTransform(&previous);
  g_ctx->SetTransform(D2D1::Matrix3x2F(size, 0.f, 0.f, size,
                                      static_cast<float>(g_ptr_x), static_cast<float>(g_ptr_y)));
  g_ctx->FillGeometry(g_cursor_shape, g_br_white);
  g_ctx->DrawGeometry(g_cursor_shape, g_br_ink, 1.15f);
  g_ctx->SetTransform(previous);
}
} // namespace

// ============================================================================
// PUBLIC API
// ============================================================================
// Persistent failed-launch card and its crash-report reader. These live here,
// outside the file-local namespace above, because ui.h declares them.
void ui_launch_failure_show(const std::string& game, const std::string& detail,
                            uint32_t code, bool host_fault,
                            const std::string& support_why) {
  g_launch_card.visible = true;
  g_launch_card.dismissed = false;
  g_launch_card.game = game;
  g_launch_card.detail = detail;
  g_launch_card.code = code;
  g_launch_card.host_fault = host_fault;
  g_launch_card.support_why = support_why;
}

void ui_launch_failure_dismiss() {
  if (!g_launch_card.visible) return;
  g_launch_card.visible = false;
  g_launch_card.dismissed = true;
}

void ui_launch_failure_clear() {
  // A new launch replaces the card; this is not a dismissal to persist.
  g_launch_card.visible = false;
}

bool ui_launch_failure_visible() { return g_launch_card.visible; }

bool ui_launch_failure_take_dismissed() {
  const bool was = g_launch_card.dismissed;
  g_launch_card.dismissed = false;
  return was;
}

// ---- full-screen launch loader -------------------------------------------
// main.cpp shows it the moment a launch is requested; the stage machine is the
// only thing that moves its line and bar, and it holds the failed stage until
// the user retries, reads the log, or dismisses it.
void ui_launch_loader_show(const std::wstring& title, const std::string& art_key) {
  const launch_stage_snapshot snapshot = launch_stage_get();
  const bool already_open = g_loader.visible && g_loader.title == title;
  // A fresh opening animates in from the first stage; a loader returning with
  // its failure re-animates onto the frozen stage. `seen` is NOT reset here:
  // the audio cue must fire on the real transition the stage machine made, not
  // on a redraw of the same state (a re-shown failure stays silent).
  if (!already_open || snapshot.state == launch_stage_state::failed) {
    g_loader.entrance = 0.0f;
    g_loader.shown_progress = launch_stage_progress(snapshot);
  }
  g_loader.visible = true;
  g_loader.title = title;
  g_loader.art_key = art_key;
}

void ui_launch_loader_hide() { g_loader.visible = false; }

bool ui_launch_loader_visible() { return g_loader.visible; }

bool ui_launch_loader_failed() {
  return g_loader.visible && launch_stage_get().state == launch_stage_state::failed;
}

void ui_crash_log_show(std::wstring title, std::vector<std::wstring> lines) {
  g_crash_log.open = true;
  g_crash_log.title = std::move(title);
  g_crash_log.lines = std::move(lines);
  g_crash_log.scroll = 0;
}

void ui_crash_log_hide() {
  g_crash_log.open = false;
  g_crash_log.lines.clear();
  g_crash_log.scroll = 0;
}

bool ui_crash_log_visible() { return g_crash_log.open; }

void ui_crash_log_scroll(int delta) {
  const crash_log_layout l = get_crash_log_layout();
  const int total = static_cast<int>(g_crash_log.lines.size());
  g_crash_log.scroll =
      std::clamp(g_crash_log.scroll + delta, 0, std::max(0, total - l.rows));
}

static bool is_steam_qr_modal_active() {
  const bool qr_active =
      (g_qr_size > 0 && g_qr_text.find("s.team") != std::string::npos);
  return (!g_steam_signed_in && g_steam_section == steam_section::library &&
          !g_detail_open) ||
         (g_steam_relink_modal && qr_active && !g_detail_open);
}

void ui_steam_nav_up() {
  if (g_steam_panel != steam_panel::none && !g_detail_open) {
    steam_panel_move(0, -1);
    return;
  }
  if (g_detail_open) {
    if (g_detail_btn > 0) {
      --g_detail_btn;
      ui_sfx_move();
    }
    return;
  }
  if (is_steam_qr_modal_active() && g_steam_focus != steam_focus_zone::sidebar) return;
  if (g_steam_focus == steam_focus_zone::sidebar) {
    if (g_steam_sidebar_idx > 0) {
      --g_steam_sidebar_idx;
      if (g_steam_sidebar_idx <= 2) select_steam_section(g_steam_sidebar_idx);
      ui_sfx_move();
    }
    return;
  }
  if (g_steam_section == steam_section::library) {
    if (g_steam_selected >= 5) {
      g_steam_selected -= 5;
      ui_sfx_move();
    }
  } else if (g_steam_section == steam_section::store) {
    if (g_store_row > 0) {
      --g_store_row;
      ui_sfx_move();
    } else if (g_store_row == 0) {
      g_store_row = -1;
      ui_sfx_move();
    }
  } else if (g_steam_section == steam_section::downloads) {
    if (g_dl_selected > 0) {
      --g_dl_selected;
      ui_sfx_move();
    }
  }
}

void ui_steam_nav_down() {
  if (g_steam_panel != steam_panel::none && !g_detail_open) {
    steam_panel_move(0, 1);
    return;
  }
  if (g_detail_open) {
    if (g_detail_btn < 1) {
      ++g_detail_btn;
      ui_sfx_move();
    }
    return;
  }
  if (is_steam_qr_modal_active() && g_steam_focus != steam_focus_zone::sidebar) return;
  if (g_steam_focus == steam_focus_zone::sidebar) {
    const int max_idx = g_steam_signed_in ? steam_signout_row : steam_notifications_row;
    if (g_steam_sidebar_idx < max_idx) {
      ++g_steam_sidebar_idx;
      if (g_steam_sidebar_idx <= 2) select_steam_section(g_steam_sidebar_idx);
      ui_sfx_move();
    }
    return;
  }
  if (g_steam_section == steam_section::library) {
    const int total = static_cast<int>(g_steam_library.size());
    if (total > 0 && (g_steam_selected / 5) < ((total - 1) / 5)) {
      g_steam_selected = std::min(total - 1, g_steam_selected + 5);
      ui_sfx_move();
    }
  } else if (g_steam_section == steam_section::store) {
    const int total = current_store_count();
    if (g_store_row < 0 && total > 0) {
      g_store_row = 0;
      ui_sfx_move();
    } else if (g_store_row >= 0 && g_store_row + 1 < total) {
      ++g_store_row;
      ui_sfx_move();
    }
  } else if (g_steam_section == steam_section::downloads) {
    const int total = static_cast<int>(get_active_steam_downloads().size());
    if (g_dl_selected + 1 < total) {
      ++g_dl_selected;
      ui_sfx_move();
    }
  }
}

void ui_steam_nav_left() {
  if (g_steam_panel != steam_panel::none && !g_detail_open) {
    steam_panel_move(-1, 0);
    return;
  }
  if (g_detail_open) {
    if (g_detail_btn > 0) {
      --g_detail_btn;
      ui_sfx_move();
    }
    return;
  }
  if (g_steam_focus == steam_focus_zone::sidebar) return;
  if (g_steam_section == steam_section::library) {
    if (g_steam_library.empty() || (g_steam_selected % 5) == 0) {
      g_steam_focus = steam_focus_zone::sidebar;
      g_steam_sidebar_idx = 0;
      ui_sfx_move();
    } else {
      --g_steam_selected;
      ui_sfx_move();
    }
  } else if (g_steam_section == steam_section::store) {
    if (g_store_row < 0 && g_store_category > 0) {
      --g_store_category;
      ensure_store_category_loaded(g_store_category, false);
      ui_sfx_move();
    } else {
      g_steam_focus = steam_focus_zone::sidebar;
      g_steam_sidebar_idx = 1;
      ui_sfx_move();
    }
  } else if (g_steam_section == steam_section::downloads) {
    g_steam_focus = steam_focus_zone::sidebar;
    g_steam_sidebar_idx = 2;
    ui_sfx_move();
  }
}

void ui_steam_nav_right() {
  if (g_steam_panel != steam_panel::none && !g_detail_open) {
    steam_panel_move(1, 0);
    return;
  }
  if (g_detail_open) {
    if (g_detail_btn < 1) {
      ++g_detail_btn;
      ui_sfx_move();
    }
    return;
  }
  if (is_steam_qr_modal_active() && g_steam_focus != steam_focus_zone::sidebar) return;
  if (g_steam_focus == steam_focus_zone::sidebar) {
    if (g_steam_sidebar_idx <= 2) {
      select_steam_section(g_steam_sidebar_idx);
      g_steam_focus = steam_focus_zone::content;
      if (g_steam_section == steam_section::store &&
          current_store_count() == 0) {
        g_store_row = -1;
      }
      ui_sfx_move();
    }
    return;
  }
  if (g_steam_section == steam_section::library) {
    if (g_steam_selected + 1 < static_cast<int>(g_steam_library.size())) {
      ++g_steam_selected;
      ui_sfx_move();
    }
  } else if (g_steam_section == steam_section::store) {
    if (g_store_row < 0 && g_store_category < 2) {
      ++g_store_category;
      ensure_store_category_loaded(g_store_category, false);
      ui_sfx_move();
    }
  }
}

bool ui_steam_back() {
  if (g_detail_open) {
    if (g_detail_buy_qr) {
      g_detail_buy_qr = false;
      g_detail_btn = 0;
      ui_sfx_back();
      return true;
    }
    g_detail_open = false;
    g_steam_focus = steam_focus_zone::content;
    ui_sfx_back();
    return true;
  }
  if (g_steam_panel != steam_panel::none) {
    g_steam_panel = steam_panel::none;
    g_search_editing = false;
    g_steam_focus = steam_focus_zone::sidebar;
    ui_sfx_back();
    return true;
  }
  if (g_steam_relink_modal) {
    g_steam_relink_modal = false;
    ui_sfx_back();
    return true;
  }
  return false;
}

ui_click ui_steam_activate() {
  if (g_detail_open) {
    if (g_detail_btn == 1) {
      ui_steam_back();
      return {ui_click_type::none, 0};
    }
    if (g_detail_buy_qr) {
      return {ui_click_type::steam_refresh, 0};
    }
    const bool owned_in_lib = std::any_of(
        g_steam_library.begin(), g_steam_library.end(),
        [](const ui_steam_item& it) {
          return it.app_id == g_detail_app_id && g_detail_app_id != 0;
        });
    if (owned_in_lib || !g_detail_from_store) {
      return {ui_click_type::steam_action, static_cast<int>(g_detail_app_id)};
    }
    g_detail_buy_qr = true;
    g_detail_btn = 0;
    ui_sfx_confirm();
    return {ui_click_type::none, 0};
  }
  if (g_steam_panel != steam_panel::none) {
    if (steam_social_can_link()) return steam_social_open_link();
    activate_steam_panel();
    return {ui_click_type::none, 0};
  }
  if (is_steam_qr_modal_active() && g_steam_focus != steam_focus_zone::sidebar) {
    return {ui_click_type::steam_qr, 0};
  }
  if (g_steam_focus == steam_focus_zone::sidebar) {
    if (g_steam_sidebar_idx == steam_relink_row && g_steam_signed_in) {
      g_steam_relink_modal = true;
      return {ui_click_type::steam_qr, 0};
    }
    if (g_steam_sidebar_idx == steam_signout_row && g_steam_signed_in) {
      return {ui_click_type::steam_sign_out, 0};
    }
    if (g_steam_sidebar_idx >= steam_search_row && g_steam_sidebar_idx <= steam_notifications_row) {
      open_steam_panel(g_steam_sidebar_idx);
      return {ui_click_type::none, 0};
    }
    select_steam_section(g_steam_sidebar_idx);
    g_steam_focus = steam_focus_zone::content;
    if (g_steam_section == steam_section::store &&
        current_store_count() == 0) {
      g_store_row = -1;
    }
    ui_sfx_confirm();
    return {ui_click_type::none, 0};
  }
  if (g_steam_section == steam_section::library) {
    if (!g_steam_library.empty() && g_steam_selected >= 0 &&
        g_steam_selected < static_cast<int>(g_steam_library.size())) {
      open_steam_detail_from_library(g_steam_library[g_steam_selected]);
    }
    return {ui_click_type::none, 0};
  }
  if (g_steam_section == steam_section::store) {
    if (g_store_row < 0) {
      bool retry = false;
      int cnt = 0;
      {
        std::lock_guard<std::mutex> lk(g_store_mu);
        const auto& c = g_store_cats[g_store_category];
        retry = !c.loading && !c.loaded;
        cnt = static_cast<int>(c.items.size());
      }
      if (retry) {
        ensure_store_category_loaded(g_store_category, true);
      } else if (cnt > 0) {
        g_store_row = 0;
        ui_sfx_move();
      }
      return {ui_click_type::none, 0};
    }
    steam_store_item picked;
    bool have = false;
    {
      std::lock_guard<std::mutex> lk(g_store_mu);
      const auto& items = g_store_cats[g_store_category].items;
      if (g_store_row >= 0 && g_store_row < static_cast<int>(items.size())) {
        picked = items[g_store_row];
        have = true;
      }
    }
    if (have) {
      sync_store_item_with_library(picked);
      open_steam_detail_from_store(picked);
    }
    return {ui_click_type::none, 0};
  }
  if (g_steam_section == steam_section::downloads) {
    const auto dls = get_active_steam_downloads();
    if (!dls.empty() && g_dl_selected >= 0 &&
        g_dl_selected < static_cast<int>(dls.size())) {
      return {ui_click_type::steam_action,
              static_cast<int>(dls[g_dl_selected].app_id)};
    }
  }
  return {ui_click_type::none, 0};
}

unsigned ui_steam_selected_app() {
  if (g_detail_open) return g_detail_app_id;
  if (g_steam_section == steam_section::downloads) {
    const auto dls = get_active_steam_downloads();
    if (g_dl_selected >= 0 && g_dl_selected < static_cast<int>(dls.size())) {
      return dls[g_dl_selected].app_id;
    }
    return 0;
  }
  if (g_steam_section == steam_section::store) {
    std::lock_guard<std::mutex> lk(g_store_mu);
    const auto& items = g_store_cats[g_store_category].items;
    if (g_store_row >= 0 && g_store_row < static_cast<int>(items.size())) {
      return items[g_store_row].app_id;
    }
    return 0;
  }
  return g_steam_selected >= 0 &&
                 g_steam_selected < static_cast<int>(g_steam_library.size())
             ? g_steam_library[g_steam_selected].app_id
             : 0;
}

void ui_steam_cycle_filter(int direction) {
  const int next = (static_cast<int>(g_steam_section) + direction + 3) % 3;
  g_steam_sidebar_idx = next;
  select_steam_section(next);
  ui_sfx_move();
}

void ui_set_steam_account(bool signed_in, uint64_t steamid64,
                          std::wstring persona, std::wstring status_line) {
  g_steam_signed_in = signed_in;
  g_steam_id64 = steamid64;
  g_steam_persona = std::move(persona);
  g_steam_status_line = std::move(status_line);
  if (!signed_in && g_steam_sidebar_idx >= steam_relink_row) g_steam_sidebar_idx = 0;
}

void ui_set_steam_items(std::vector<ui_steam_item> items) {
  const unsigned selected_app =
      (g_steam_selected >= 0 &&
       g_steam_selected < static_cast<int>(g_steam_library.size()))
          ? g_steam_library[g_steam_selected].app_id
          : 0;
  g_steam_installed = std::count_if(items.begin(), items.end(),
      [](const auto& item) { return item.installed; });
  g_steam_downloading = std::count_if(items.begin(), items.end(),
      [](const auto& item) { return item.downloading || item.queued; });
  g_steam_library = std::move(items);
  const auto selected = std::find_if(g_steam_library.begin(), g_steam_library.end(),
      [selected_app](const auto& item) { return item.app_id == selected_app; });
  if (selected != g_steam_library.end()) {
    g_steam_selected = static_cast<int>(selected - g_steam_library.begin());
  } else {
    g_steam_selected = std::clamp(
        g_steam_selected, 0,
        std::max(0, static_cast<int>(g_steam_library.size()) - 1));
  }
  const int dl_cnt = static_cast<int>(g_steam_downloading);
  g_dl_selected = std::clamp(g_dl_selected, 0, std::max(0, dl_cnt - 1));
}

void ui_set_steam_friends(const std::vector<ui_steam_friend>& friends) {
  g_steam_friends = friends;
}

void ui_set_steam_social(std::wstring status, bool friends_loaded, bool needs_relink,
                         std::vector<std::wstring> notifications) {
  g_social_status = std::move(status);
  g_social_friends_loaded = friends_loaded;
  g_social_needs_relink = needs_relink;
  g_social_notifications = std::move(notifications);
}

bool ui_steam_search_typing() {
  return g_screen == UI_STEAM && g_steam_panel == steam_panel::search &&
         g_search_editing && !g_detail_open;
}
void ui_steam_search_append(uint32_t cp) {
  if (cp < 32 || cp == 0x7f || (cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff ||
      g_search_text.size() >= 70) return;
  if (cp > 0xffff) {
    cp -= 0x10000;
    g_search_text.push_back(wchar_t(0xd800 + (cp >> 10)));
    cp = 0xdc00 + (cp & 0x3ff);
  }
  g_search_text.push_back(wchar_t(cp));
}
void ui_steam_search_erase() {
  if (g_search_text.empty()) return;
  const wchar_t last = g_search_text.back();
  g_search_text.pop_back();
  if (last >= 0xdc00 && last <= 0xdfff && !g_search_text.empty()) g_search_text.pop_back();
}
void ui_steam_search_submit() { submit_steam_search(); }

void ui_set_steam_achievements(const std::vector<ui_steam_ach>& achs) {
  g_steam_achs = achs;
}

void ui_quick_menu_nav_up() {
  if (g_qm_selected > 0) {
    --g_qm_selected;
    ui_sfx_move();
  }
}
void ui_quick_menu_nav_down() {
  if (g_qm_selected < 5) {
    ++g_qm_selected;
    ui_sfx_move();
  }
}
int ui_quick_menu_selected() { return g_qm_selected; }

void ui_set_input_mode(bool controller_active, dashboard_input active_input, controller_battery battery) {
  g_controller_active = controller_active;
  g_status_input = active_input;
  g_status_battery = battery;
}

void ui_set_pointer_pos(int x, int y) {
  g_ptr_x = x;
  g_ptr_y = y;
}

void ui_set_cursor_visible(bool visible) { g_cursor_visible = visible; }
bool ui_can_draw_cursor() { return prepare_vector_cursor(); }

int ui_settings_step(int direction) {
  const auto& rows = k_settings_sections[selected_settings_section()].rows;
  const auto current = std::find(rows.begin(), rows.end(), g_set_selected);
  const int index = current == rows.end() ? 0 : static_cast<int>(current - rows.begin());
  return rows[std::clamp(index + direction, 0, static_cast<int>(rows.size()) - 1)];
}

int ui_settings_next_section() {
  const int next = (selected_settings_section() + 1) % static_cast<int>(std::size(k_settings_sections));
  return k_settings_sections[next].rows.front();
}


void ui_toast(std::wstring message, float duration_sec) {
  std::lock_guard<std::mutex> lk(g_toast_mu);
  g_toast_msg = std::move(message);
  g_toast_max = std::max(0.5f, duration_sec);
  g_toast_ttl = g_toast_max;
}

void ui_set_storage(double used_gb, double total_gb) {
  g_storage_used_gb = used_gb;
  g_storage_total_gb = total_gb;
}

void ui_set_usb_devices(std::vector<std::wstring> volume_summaries,
                        std::vector<ui_usb_item> items) {
  g_usb_volumes = std::move(volume_summaries);
  g_usb_items = std::move(items);
  if (g_usb_items.empty()) {
    g_usb_selected = 0;
  } else if (g_usb_selected >= (int)g_usb_items.size()) {
    g_usb_selected = (int)g_usb_items.size() - 1;
  }
}

void ui_set_usb_progress(bool installing, float install_pct, std::wstring install_label) {
  g_usb_installing = installing;
  g_usb_install_pct = install_pct;
  g_usb_install_label = std::move(install_label);
}

int ui_library_filter() { return g_lib_filter; }
void ui_library_set_filter(int filter) { g_lib_filter = std::clamp(filter, 0, 1); }
int ui_usb_selected() { return g_usb_selected; }
void ui_usb_nav_up() {
  if (g_usb_selected > 0) {
    --g_usb_selected;
    ui_sfx_move();
  }
}
void ui_usb_nav_down() {
  if (g_usb_selected + 1 < (int)g_usb_items.size()) {
    ++g_usb_selected;
    ui_sfx_move();
  }
}

void ui_set_upload_progress(uint64_t done_bytes, uint64_t total_bytes,
                            std::wstring label) {
  g_upload_done = done_bytes;
  g_upload_total = total_bytes;
  g_upload_label = std::move(label);
}

void ui_set_tools(const std::vector<ui_tool_item>& tools, int selected,
                  std::wstring last_result) {
  g_tools = tools;
  if (!g_tools.empty()) {
    g_tool_selected = std::clamp(selected, 0, (int)g_tools.size() - 1);
  } else {
    g_tool_selected = 0;
  }
  g_tool_result = std::move(last_result);
}

void ui_set_tools_title(std::wstring title) {
  g_tools_title = title.empty() ? L"Console Tools" : std::move(title);
}

void ui_tools_nav_up() {
  if (g_tool_selected > 0) {
    --g_tool_selected;
    ui_sfx_move();
  }
}

void ui_tools_nav_down() {
  if (g_tool_selected + 1 < (int)g_tools.size()) {
    ++g_tool_selected;
    ui_sfx_move();
  }
}

int ui_tools_selected() { return g_tool_selected; }

void ui_log_scroll(int delta) {
  g_log_scroll_offset = std::max(0, g_log_scroll_offset + delta);
}

void ui_set_delete_confirm(int game_index) { g_delete_confirm_idx = game_index; }

void ui_set_telemetry_modal(bool visible) {
  g_telemetry_modal = visible;
  if (visible) g_telemetry_modal_sel = 0;
}
bool ui_telemetry_modal_visible() { return g_telemetry_modal; }
void ui_telemetry_modal_select(int index) {
  const int clamped = std::clamp(index, 0, 1);
  if (g_telemetry_modal_sel != clamped) {
    g_telemetry_modal_sel = clamped;
    ui_sfx_move();
  }
}
int ui_telemetry_modal_selected() { return g_telemetry_modal_sel; }

void ui_feedback_open() {
  g_feedback = {};
  g_feedback.page = feedback_page::category;
}

void ui_feedback_show_failure(const std::string& game, const std::string& result,
                              const std::string& launch_id) {
  if (ui_feedback_visible() || g_update_modal || g_telemetry_modal) return;
  g_feedback = {};
  g_feedback.page = feedback_page::failure;
  g_feedback.kind = feedback_kind::bug;
  g_feedback.game = game;
  g_feedback.result = result;
  g_feedback.launch_id = launch_id;
  g_feedback.focus = 1;  // Acknowledging the error never sends feedback.
}

bool ui_feedback_visible() { return g_feedback.page != feedback_page::closed; }
bool ui_feedback_typing() { return g_feedback.page == feedback_page::compose; }

void ui_feedback_append(uint32_t cp) {
  if (!ui_feedback_typing() || cp < 32 || (cp >= 0x7f && cp <= 0x9f) ||
      (cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff) return;
  auto& text = g_feedback.text;
  if (text.size() + (cp > 0xffff ? 2 : 1) > k_feedback_max_characters) return;
  if (cp > 0xffff) {
    cp -= 0x10000;
    text.push_back(static_cast<wchar_t>(0xd800 + (cp >> 10)));
    cp = 0xdc00 + (cp & 0x3ff);
  }
  text.push_back(static_cast<wchar_t>(cp));
  g_feedback.submission_id.clear();
  g_feedback.notice.clear();
}

void ui_feedback_erase() {
  auto& text = g_feedback.text;
  if (!ui_feedback_typing() || text.empty()) return;
  if (text.back() >= 0xdc00 && text.back() <= 0xdfff) text.pop_back();
  text.pop_back();
  g_feedback.submission_id.clear();
  g_feedback.notice.clear();
}

void ui_feedback_move(int horizontal, int vertical) {
  if (g_feedback.sending) return;
  auto& focus = g_feedback.focus;
  const int before = focus;
  if (ui_feedback_typing() && focus < k_feedback_keys) {
    const int column = focus % k_feedback_columns;
    const int row = focus / k_feedback_columns;
    if (vertical > 0 && row == k_feedback_keys / k_feedback_columns - 1) {
      focus = k_feedback_keys + column * 4 / k_feedback_columns;
    } else {
      const int new_row = std::clamp(row + vertical, 0, 3);
      focus = new_row * k_feedback_columns +
              std::clamp(column + horizontal, 0, k_feedback_columns - 1);
    }
  } else if (ui_feedback_typing() && vertical < 0) {
    focus = k_feedback_keys - k_feedback_columns + (focus - k_feedback_keys) * k_feedback_columns / 4;
  } else {
    const int first = ui_feedback_typing() ? k_feedback_keys : 0;
    focus = std::clamp(focus + horizontal + vertical, first, feedback_button_count() - 1);
  }
  if (focus != before) ui_sfx_move();
}

void ui_feedback_review() {
  if (!ui_feedback_typing()) return;
  if (!feedback_can_review()) {
    g_feedback.notice = L"Write a message first.";
    return;
  }
  g_feedback.page = feedback_page::review;
  g_feedback.focus = g_feedback.game.empty() ? 0 : 1;
  g_feedback.notice.clear();
  const auto model = telemetry_console_family(detect_console_generation());
  g_feedback.metadata = L"Included · Build " + utf8_to_wstring(telemetry_app_version()) +
                        L" · Console " + utf8_to_wstring(model);
}

void ui_feedback_back() {
  if (g_feedback.sending) return;
  if (g_feedback.page == feedback_page::games) {
    g_feedback.page = feedback_page::review;
    g_feedback.focus = 2;
  } else if (g_feedback.page == feedback_page::review) {
    g_feedback.page = feedback_page::compose;
    g_feedback.focus = k_feedback_keys + 2;
    g_feedback.notice.clear();
  } else {
    g_feedback = {};
  }
  ui_sfx_back();
}

void ui_feedback_activate() {
  if (g_feedback.sending) return;
  const int focus = g_feedback.focus;
  switch (g_feedback.page) {
    case feedback_page::failure:
    case feedback_page::category: {
      const bool failure = g_feedback.page == feedback_page::failure;
      if (focus == (failure ? 1 : 2)) {
        ui_feedback_back();
        return;
      }
      g_feedback.kind = failure || focus == 1 ? feedback_kind::bug : feedback_kind::feature;
      g_feedback.page = feedback_page::compose;
      g_feedback.focus = k_feedback_columns;
      break;
    }
    case feedback_page::compose:
      if (focus < k_feedback_keys) ui_feedback_append(k_feedback_keyboard[focus]);
      else if (focus == k_feedback_keys) ui_feedback_append(' ');
      else if (focus == k_feedback_keys + 1) ui_feedback_erase();
      else if (focus == k_feedback_keys + 2) ui_feedback_review();
      else ui_feedback_back();
      break;
    case feedback_page::review:
      if (focus == 1) {
        ui_feedback_back();
      } else if (focus == 2) {
        if (g_feedback.result.empty()) {
          g_feedback.page = feedback_page::games;
          g_feedback.focus = 0;
        } else {
          g_feedback.attach = !g_feedback.attach;
          g_feedback.submission_id.clear();
        }
      } else {
        feedback_input input;
        input.kind = g_feedback.kind;
        input.message = wstring_to_utf8(g_feedback.text);
        if (g_feedback.attach) {
          input.game = g_feedback.game;
          input.launch_result = g_feedback.result;
          if (trt_settings_crash_report()) input.launch_id = g_feedback.launch_id;
        }
        g_feedback.sending = telemetry_send_feedback_async(input, g_feedback.submission_id);
        g_feedback.notice = g_feedback.sending ? L"Sending feedback…" : L"Another submission is in progress.";
      }
      break;
    case feedback_page::games:
      g_feedback.game = focus > 0 && focus <= static_cast<int>(g_games.size()) ?
          telemetry_leaf_name(wstring_to_utf8(g_games[focus - 1].name)) : std::string{};
      g_feedback.attach = !g_feedback.game.empty();
      g_feedback.submission_id.clear();
      g_feedback.page = feedback_page::review;
      g_feedback.focus = 2;
      break;
    case feedback_page::closed: return;
  }
  ui_sfx_confirm();
}

void ui_feedback_poll() {
  if (!g_feedback.sending) return;
  const auto status = telemetry_take_feedback_status();
  if (status == feedback_status::sending || status == feedback_status::idle) return;
  g_feedback.sending = false;
  if (status == feedback_status::sent) {
    g_feedback = {};
    ui_toast(L"Feedback sent. Thank you.", 3.0f);
  } else if (status == feedback_status::rejected) {
    g_feedback.notice = L"The report was rejected. Edit the message and try again.";
  } else {
    g_feedback.notice = L"Couldn’t confirm delivery. Your draft is ready to retry.";
  }
}

void ui_update_modal_show(const release_info& info) {
  g_update_info = info;
  g_update_modal = true;
  g_update_modal_sel = 0;
}
void ui_update_modal_hide() { g_update_modal = false; }
bool ui_update_modal_visible() { return g_update_modal; }
void ui_update_modal_select(int index) { g_update_modal_sel = index; }
int ui_update_modal_selected() { return g_update_modal_sel; }

int32_t ui_init(unsigned width, unsigned height, void* d2d_factory_v,
             void* dwrite_factory_v, void* d2d_device_v, void* swapchain_v) {
  if (!width || !height || !d2d_factory_v || !dwrite_factory_v ||
      !d2d_device_v || !swapchain_v) return E_INVALIDARG;
  // The direct-to-Home startup should deliver a complete frame immediately.
  // Explicit startup video and subsequent tab changes set their own reveal clocks.
  g_intro_t = g_tab_t = 10.0f;
  g_boot_was_active = false;
  g_last_gen_ui = get_detected_console_info().is_last_gen;
  g_w = (float)width;
  g_h = (float)height;
  g_factory = (ID2D1Factory1*)d2d_factory_v;
  g_d2d_device = (ID2D1Device*)d2d_device_v;
  g_dw = (IDWriteFactory*)dwrite_factory_v;
  g_swap = (IDXGISwapChain1*)swapchain_v;
  if (g_factory) g_factory->AddRef();
  if (g_dw) g_dw->AddRef();
  if (g_d2d_device) g_d2d_device->AddRef();
  if (g_swap) g_swap->AddRef();

  HRESULT hr = g_d2d_device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &g_ctx);
  if (FAILED(hr)) {
    ui_shutdown();
    return hr;
  }
  auto create_brush = [&](D2D1_COLOR_F color, ID2D1SolidColorBrush** brush) {
    if (SUCCEEDED(hr)) hr = g_ctx->CreateSolidColorBrush(color, brush);
  };

  create_brush(D2D1::ColorF(1.000f, 1.000f, 1.000f, 1.0f), &g_br_white);
  create_brush(D2D1::ColorF(0.843f, 0.925f, 0.659f, 1.0f), &g_br_accent);
  create_brush(D2D1::ColorF(0.704f, 0.797f, 0.541f, 1.0f), &g_br_accent2);
  create_brush(D2D1::ColorF(0.078f, 0.075f, 0.094f, 1.0f), &g_br_ink);
  create_brush(D2D1::ColorF(0.895f, 0.885f, 0.905f, 1.0f), &g_br_sub);
  create_brush(D2D1::ColorF(0.683f, 0.722f, 0.663f, 1.0f), &g_br_dim);
  create_brush(D2D1::ColorF(0.110f, 0.118f, 0.149f, 0.86f), &g_br_glass);
  create_brush(D2D1::ColorF(0.165f, 0.176f, 0.220f, 0.92f), &g_br_glass2);
  create_brush(D2D1::ColorF(0.75f, 0.80f, 0.70f, 0.23f), &g_br_border);
  create_brush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.38f), &g_br_border_hi);
  create_brush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f), &g_br_pill_bg);
  create_brush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.62f), &g_br_shadow);
  create_brush(D2D1::ColorF(0.043f, 0.053f, 0.038f, 0.65f), &g_br_scrim);
  create_brush(D2D1::ColorF(0.043f, 0.053f, 0.038f, 0.87f), &g_br_scrim_deep);
  create_brush(D2D1::ColorF(0.208f, 0.780f, 0.349f, 1.0f), &g_br_xbox_a);
  create_brush(D2D1::ColorF(0.898f, 0.282f, 0.302f, 1.0f), &g_br_xbox_b);
  create_brush(D2D1::ColorF(0.169f, 0.541f, 1.000f, 1.0f), &g_br_xbox_x);
  create_brush(D2D1::ColorF(0.961f, 0.718f, 0.000f, 1.0f), &g_br_xbox_y);

  // Steam's Room hardcoded palette (never overridden by theme presets)
  create_brush(D2D1::ColorF(0.110f, 0.125f, 0.102f, 1.0f), &g_br_stm_panel);
  create_brush(D2D1::ColorF(0.141f, 0.161f, 0.137f, 1.0f), &g_br_stm_panel_hi);
  create_brush(D2D1::ColorF(102.0f / 255.0f, 192.0f / 255.0f, 244.0f / 255.0f, 0.25f), &g_br_stm_border);
  create_brush(D2D1::ColorF(26.0f / 255.0f, 159.0f / 255.0f, 1.0f, 1.0f), &g_br_stm_blue);
  create_brush(D2D1::ColorF(102.0f / 255.0f, 192.0f / 255.0f, 244.0f / 255.0f, 1.0f), &g_br_stm_blue_hi);
  create_brush(D2D1::ColorF(26.0f / 255.0f, 159.0f / 255.0f, 1.0f, 0.18f), &g_br_stm_blue_dim);
  create_brush(D2D1::ColorF(76.0f / 255.0f, 107.0f / 255.0f, 34.0f / 255.0f, 1.0f), &g_br_stm_green_bg);
  create_brush(D2D1::ColorF(164.0f / 255.0f, 208.0f / 255.0f, 7.0f / 255.0f, 1.0f), &g_br_stm_green_txt);
  create_brush(D2D1::ColorF(0.298f, 0.851f, 0.392f, 1.0f), &g_br_stm_online);
  create_brush(D2D1::ColorF(143.0f / 255.0f, 152.0f / 255.0f, 160.0f / 255.0f, 1.0f), &g_br_stm_gray);
  create_brush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &g_br_stm_white);
  create_brush(D2D1::ColorF(10.0f / 255.0f, 16.0f / 255.0f, 23.0f / 255.0f, 0.76f), &g_br_stm_scrim);
  create_brush(D2D1::ColorF(15.0f / 255.0f, 23.0f / 255.0f, 34.0f / 255.0f, 0.85f), &g_br_stm_track);
  create_brush(D2D1::ColorF(0.780f, 0.240f, 0.255f, 1.0f), &g_br_stm_danger);

  auto create_font = [&](DWRITE_FONT_WEIGHT weight, float size, IDWriteTextFormat** format) {
    if (SUCCEEDED(hr))
      hr = g_dw->CreateTextFormat(L"Segoe UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                  DWRITE_FONT_STRETCH_NORMAL, size, L"en-US", format);
  };
  const float fscale = std::min(g_w / 1440.0f, g_h / 810.0f);
  create_font(DWRITE_FONT_WEIGHT_BOLD, 50.0f * fscale, &g_f_hero);
  create_font(DWRITE_FONT_WEIGHT_BOLD, 36.0f * fscale, &g_f_hero_md);
  create_font(DWRITE_FONT_WEIGHT_BOLD, 44.0f * fscale, &g_f_stat);
  create_font(DWRITE_FONT_WEIGHT_SEMI_BOLD, 24.0f * fscale, &g_f_h2);
  create_font(DWRITE_FONT_WEIGHT_SEMI_BOLD, 18.0f * fscale, &g_f_nav);
  create_font(DWRITE_FONT_WEIGHT_NORMAL, 16.5f * fscale, &g_f_body);
  create_font(DWRITE_FONT_WEIGHT_NORMAL, 14.0f * fscale, &g_f_small);
  g_dw->CreateTextFormat(L"Consolas", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                         DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                         13.5f * fscale, L"en-US", &g_f_mono);
  create_font(DWRITE_FONT_WEIGHT_BOLD, 12.5f * fscale, &g_f_btn);

  if (FAILED(hr)) {
    ui_shutdown();
    return hr;
  }
  ui_apply_theme_if_dirty();
  const auto logo_properties = D2D1::BitmapProperties(
      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
  g_ctx->CreateBitmap(D2D1::SizeU(k_mascot_w, k_mascot_h), k_mascot_bgra,
                      k_mascot_w * 4, logo_properties, &g_logo_bmp);
  const auto ink = g_br_ink->GetColor();
  const auto byte = [](float channel) { return static_cast<uint32_t>(channel * 255 + .5f); };
  const uint32_t bgra = byte(ink.b * ink.a) | (byte(ink.g * ink.a) << 8) |
                        (byte(ink.r * ink.a) << 16) | (byte(ink.a) << 24);
  const auto atlas = motion::dissolve_atlas(bgra);
  if (FAILED(g_ctx->CreateBitmap(
          D2D1::SizeU(motion::dissolve_columns, motion::dissolve_rows * motion::dissolve_frames),
          atlas.data(), motion::dissolve_columns * sizeof(uint32_t), logo_properties,
          g_dissolve_atlas.put()))) {
    log_line("dashboard: pixel transition texture unavailable");
  }
  return S_OK;
}

void ui_shutdown() {
  g_applied_theme = -1;
  g_applied_bg_style = -1;
  g_applied_bg_brightness = -1;
  for (auto& kv : g_cover_bmps) {
    if (kv.second.bmp) kv.second.bmp->Release();
  }
  g_cover_bmps.clear();
  for (auto& kv : g_hero_bmps) {
    if (kv.second.bmp) kv.second.bmp->Release();
  }
  g_hero_bmps.clear();
  for (auto& kv : g_portrait_bmps) {
    if (kv.second.bmp) kv.second.bmp->Release();
  }
  g_portrait_bmps.clear();
  auto rel = [](auto*& p) {
    if (p) { p->Release(); p = nullptr; }
  };
  rel(g_boot_bmp);
  g_boot_frame_ver = 0;
  std::vector<uint8_t>().swap(g_boot_upload);
  rel(g_logo_bmp);
  g_dissolve_atlas = nullptr;
  g_dashboard_text.clear();
  g_specular_rim = g_cover_scrim = g_ambient_scrim = nullptr;
  g_loader_scrim_lr = g_loader_scrim_bt = g_loader_scrim_top = nullptr;
  g_loader_wash = g_loader_fill = g_loader_fill_danger = g_loader_shimmer = nullptr;
  g_wifi_arcs = nullptr;
  rel(g_br_white); rel(g_br_accent); rel(g_br_accent2); rel(g_br_ink);
  rel(g_br_sub); rel(g_br_dim); rel(g_br_glass); rel(g_br_glass2);
  rel(g_br_border); rel(g_br_border_hi); rel(g_br_pill_bg); rel(g_br_shadow);
  rel(g_br_scrim); rel(g_br_scrim_deep);
  rel(g_br_xbox_a); rel(g_br_xbox_b); rel(g_br_xbox_x); rel(g_br_xbox_y);
  rel(g_br_stm_panel); rel(g_br_stm_panel_hi); rel(g_br_stm_border);
  rel(g_br_stm_blue); rel(g_br_stm_blue_hi); rel(g_br_stm_blue_dim);
  rel(g_br_stm_green_bg); rel(g_br_stm_green_txt); rel(g_br_stm_online);
  rel(g_br_stm_gray); rel(g_br_stm_white); rel(g_br_stm_scrim);
  rel(g_br_stm_track); rel(g_br_stm_danger);
  rel(g_f_hero); rel(g_f_hero_md); rel(g_f_stat); rel(g_f_h2); rel(g_f_nav);
  rel(g_f_body); rel(g_f_small); rel(g_f_mono); rel(g_f_btn);
  rel(g_cursor_shape);
  rel(g_ctx); rel(g_dw); rel(g_d2d_device); rel(g_swap); rel(g_factory);
}

void ui_set_games(std::vector<ui_game> games, int selected) {
  {
    // The Present-hook overlay draw reads g_games under
    // g_overlay_draw_mu; replacing the vector anywhere else races it.
    std::lock_guard<std::mutex> lk(g_overlay_draw_mu);
    g_games = std::move(games);
  }
  ui_set_game_selection(selected);
}

void ui_set_game_selection(int selected) {
  const int prev_sel = g_selected;
  g_selected = selected;
  if (prev_sel != g_selected) {
    // The verdict belongs to the game it was read for; the shelf presenter
    // publishes the new one on the same frame, this only avoids a stale badge.
    g_verdict_state = launch_verdict_state::unknown;
    g_verdict_line.clear();
    g_verdict_reason.clear();
  }
  if (!g_games.empty() && g_selected >= 0 && g_selected < (int)g_games.size()) {
    const std::string& next_key = g_games[g_selected].key_utf8;
    if (g_hero_cur_key.empty()) {
      g_hero_cur_key = next_key;
      g_hero_xfade_t = 1.0f;
    } else if (next_key != g_hero_cur_key) {
      g_hero_prev_key = g_hero_cur_key;
      g_hero_cur_key = next_key;
      g_hero_xfade_t = 0.0f;
      if (prev_sel != g_selected) ui_sfx_move();
    }
  }
}

void ui_set_selected_mod_badge(std::wstring badge) {
  if (g_selected >= 0 && g_selected < (int)g_games.size())
    g_games[g_selected].mod_badge = std::move(badge);
}

void ui_set_launch_verdict(launch_verdict_state state, std::wstring line,
                           std::wstring reason) {
  g_verdict_state = state;
  g_verdict_line = std::move(line);
  g_verdict_reason = std::move(reason);
}
void ui_set_setup(const std::vector<std::wstring>& steps, int done_count,
                  bool finished) {
  g_setup_steps = steps;
  g_setup_done_count = done_count;
  g_setup_finished = finished;
}
void ui_dismiss_first_run() {
  g_first_run = false;
  if (g_screen == UI_TOOLS) g_screen = UI_SHELF;
}
void ui_set_control_hint(std::wstring hint) { g_control_hint.swap(hint); }
void ui_set_transfer(std::wstring url, std::wstring status) {
  g_transfer_url.swap(url);
  g_transfer_status.swap(status);
}
void ui_motion_confirm(int x, int y) {
  ripple_time = 0;
  ripple_x = x < 0 ? motion::pointer_x : std::clamp(x / g_w, 0.f, 1.f);
  ripple_y = y < 0 ? motion::pointer_y : std::clamp(y / g_h, 0.f, 1.f);
}
void ui_motion_click(int x, int y) {
  auto& ed = motion::editor;
  float u = x / sx(1), v = y / sy(1);
  if (ed.tab == 0 && v >= 626 && v <= 756 && u >= 40 && u < 40 + 5 * 157) {
    int i = int((u - 40) / 157);
    if (u - 40 - i * 157 <= 145) {
      ed.cursor = motion::gallery_start(motion::session.draft.effect) + i;
      ed.activate(1, true);
    }
    return;
  }
  if (v >= tab_y && v < tab_y + 38 && u >= panel_x + 15 && u < panel_x + 535) {
    ed.select_tab(int((u - panel_x - 15) / 104));
    return;
  }
  if (v >= 636 && v <= 678) {
    if (u >= panel_x + 22 && u < panel_x + 260) {
      ed.cursor = int(ed.rows().size()) - 2;
      ed.activate(1, true);
    }
    if (u >= panel_x + 272 && u <= panel_x + 510)
      motion::session.cancel();
    return;
  }
  if (u < panel_x + 18 || u > panel_x + panel_w - 18 || v < row_y || v >= row_y + 7 * row_h)
    return;
  int i = ed.first() + int((v - row_y) / row_h);
  if (i < int(ed.rows().size())) {
    ed.cursor = i;
    ed.activate(u < panel_x + panel_w * .5f ? -1 : 1, true);
  }
}
void ui_set_screen(ui_screen s) {
  if (s != UI_SETTINGS)
    motion::session.cancel();
  if (s != UI_STEAM) {
    g_steam_panel = steam_panel::none;
    g_search_editing = false;
    g_detail_open = false;
    g_steam_relink_modal = false;
  }
  if (s != g_screen) {
    bool shared =
        (g_screen == UI_SHELF && s == UI_LIBRARY) || (g_screen == UI_LIBRARY && s == UI_SHELF);
    morphing_art = shared && motion::enabled(motion::morph) && last_art.right > last_art.left;
    moving_art_key = g_hero_cur_key;
    leaving_art = last_art;
    entering_art = {};
    last_art = {};
    tab_morph = {0, 0};
  }
  if (g_screen != s) {
    g_screen = s;
    g_tab_t = 0.0f;
    if (s < UI_TAB_COUNT && g_intro_t > 0.15f) ui_sfx_tab();
  }
}
void ui_set_quick_menu(bool visible) {
  g_quick_menu = visible;
  g_screen = visible ? UI_QUICKMENU : UI_SHELF;
}
void ui_set_running_game(bool running, const std::wstring& name) {
  g_island_guest_running = running;
  g_island_running_game = running ? name : std::wstring{};
  if (running) g_session_start_ms = GetTickCount64();
  g_overlay.set_guest_running(running);
}
void ui_set_fps(float fps) { g_fps = fps; }
void ui_set_sysinfo(const std::wstring& info) { g_sysinfo = info; }
void ui_set_settings(const ui_setting* rows, int count, int selected) {
  const bool moved = !g_set_rows.empty() && selected != g_set_selected;
  g_set_rows.assign(rows, rows + (count > 0 ? count : 0));
  g_set_selected = selected;
  if (moved) ui_sfx_move();
}
void ui_set_log_tail(const std::vector<std::wstring>& lines) { g_log_tail = lines; }

void ui_set_qr(const std::string& qr_text) {
  if (g_qr_text == qr_text) return;
  g_qr_text = qr_text;
  g_qr_size = 0;
  if (!qr_text.empty()) {
    uint8_t work[qrcodegen_BUFFER_LEN_MAX];
    if (qrcodegen_encodeText(qr_text.c_str(), work, g_qr, qrcodegen_Ecc_MEDIUM,
                             qrcodegen_VERSION_MIN, qrcodegen_VERSION_MAX,
                             qrcodegen_Mask_AUTO, true)) {
      g_qr_size = qrcodegen_getSize(g_qr);
    }
  }
}

ui_click ui_hit_test(int x, int y) {
  auto hits = [x, y](float l, float t, float w, float h) {
    return x >= l && y >= t && x < l + w && y < t + h;
  };
  if (g_screen == UI_QUICKMENU) {
    const float pw = sx(1040.0f);
    const float ph = sy(630.0f);
    const float px = (g_w - pw) * 0.5f;
    const float py = (g_h - ph) * 0.5f;
    const float col_y = py + sy(108.0f);
    const float left_w = pw * 0.39f;
    const float row_h = sy(56.0f);
    for (int i = 0; i < 6; ++i) {
      const float ry = col_y + i * row_h;
      if (hits(px + sx(24.0f), ry, left_w - sx(12.0f), row_h - sy(8.0f))) {
        g_qm_selected = i;
        return {ui_click_type::quick_menu_item, i};
      }
    }
    return {ui_click_type::none, 0};
  }
  if (g_update_modal) {
    const update_modal_layout l = get_update_modal_layout();
    if (hits(l.dl_x, l.btn_y, l.dl_w, l.btn_h)) {
      g_update_modal_sel = 0;
      return {ui_click_type::update_download, 0};
    }
    if (hits(l.btn_x, l.btn_y, l.btn_w, l.btn_h)) {
      g_update_modal_sel = 1;
      return {ui_click_type::update_later, 0};
    }
    return {ui_click_type::none, 0};
  }
  if (g_telemetry_modal) {
    const telemetry_modal_layout l = get_telemetry_modal_layout();
    if (hits(l.opt_in_x, l.btn_y, l.btn_w, l.btn_h)) {
      g_telemetry_modal_sel = 0;
      return {ui_click_type::telemetry_opt_in, 0};
    }
    if (hits(l.opt_out_x, l.btn_y, l.btn_w, l.btn_h)) {
      g_telemetry_modal_sel = 1;
      return {ui_click_type::telemetry_opt_out, 1};
    }
    return {ui_click_type::none, 0};
  }
  if (ui_feedback_visible()) {
    feedback_click(static_cast<float>(x), static_cast<float>(y));
    return {ui_click_type::none, 0};
  }
  if (g_crash_log.open) {
    const crash_log_layout l = get_crash_log_layout();
    if (hits(l.close_x, l.close_y, l.close_s, l.close_s) ||
        !hits(l.x, l.y, l.w, l.h)) {
      ui_crash_log_hide();
    }
    return {ui_click_type::none, 0};
  }
  // The launch loader owns the screen while a launch is in flight. A click on
  // it can only reach the failure actions once it stopped; while it runs, the
  // click is swallowed so a shelf action cannot fire underneath it.
  if (g_loader.visible) {
    const launch_loader_layout ll = get_launch_loader_layout();
    if (launch_stage_get().state == launch_stage_state::failed) {
      if (hits(ll.close_x, ll.close_y, ll.close_s, ll.close_s))
        return {ui_click_type::launch_dismiss, 0};
      if (hits(ll.retry_x, ll.button_y, ll.retry_w, ll.button_h))
        return {ui_click_type::launch_retry, 0};
      if (hits(ll.log_x, ll.button_y, ll.log_w, ll.button_h))
        return {ui_click_type::launch_view_log, 0};
    }
    return {ui_click_type::none, 0};
  }
  // The failure card floats over the bottom of Home/Library: its buttons win
  // the click and the rest of the card swallows it so a shelf action cannot
  // fire from underneath.
  if (launch_failure_card_on_screen()) {
    const launch_failure_layout l = get_launch_failure_layout();
    if (hits(l.close_x, l.close_y, l.close_s, l.close_s))
      return {ui_click_type::launch_dismiss, 0};
    if (hits(l.retry_x, l.retry_y, l.retry_w, l.retry_h))
      return {ui_click_type::launch_retry, 0};
    if (hits(l.log_x, l.log_y, l.log_w, l.log_h))
      return {ui_click_type::launch_view_log, 0};
    if (hits(l.x, l.y, l.w, l.h)) return {ui_click_type::none, 0};
  }

  // Top capsule nav bar tabs
  const nav_layout nl = get_nav_layout();
  for (int i = 0; i < UI_TAB_COUNT; ++i) {
    if (hits(nl.nav_x + i * nl.tab_w, nl.nav_y, nl.tab_w, nl.nav_h)) {
      return {ui_click_type::tab, i};
    }
  }
  // Clicking Wi-Fi icon inside the status island jumps to Tools/Transfer
  if (hits(nl.wifi_hit_x, nl.wifi_hit_y, nl.wifi_hit_w, nl.wifi_hit_h)) {
    return {ui_click_type::open_transfer, 0};
  }

  const home_columns cols = get_home_columns();
  const float pad_x = cols.pad_x;
  const float top_y = sy(108.0f);
  const float gap = cols.gap;
  const float full_w = cols.full_w;

  if (g_screen == UI_SHELF) {
    const float hero_h = sy(368.0f);
    const float right_x = cols.right_x;
    const float right_w = cols.right_w;
    const float card_h = (hero_h - gap) * 0.5f;

    // Right cards: Library -> tab 1, Storage -> Tools tab 3
    if (hits(right_x, top_y, right_w, card_h)) {
      return {ui_click_type::tab, UI_LIBRARY};
    }
    if (hits(right_x, top_y + card_h + gap, right_w, card_h)) {
      return {ui_click_type::open_transfer, 0};
    }

    // Hero buttons
    const float hp_x = pad_x + sx(32.0f);
    const float act_y = top_y + hero_h - sy(78.0f);
    const float play_w = sx(184.0f), play_h = sy(50.0f);
    if (hits(hp_x, act_y, play_w, play_h)) {
      return g_games.empty() ? ui_click{ui_click_type::open_transfer, 0}
                             : ui_click{ui_click_type::play, g_selected};
    }
    const float c1_x = hp_x + play_w + sx(16.0f);
    if (hits(c1_x, act_y, play_h, play_h)) {
      return {ui_click_type::cycle_exe, g_selected};
    }
    const float c2_x = c1_x + play_h + sx(14.0f);
    if (hits(c2_x, act_y, play_h, play_h)) {
      return {ui_click_type::open_transfer, 0};
    }

    // Continue Playing 4-card widescreen row (matches draw_home_screen)
    const float cards_y = top_y + hero_h + sy(64.0f);
    const int max_cards = 4;
    const float card_gap = sx(18.0f);
    const float card_w = (full_w - (float)(max_cards - 1) * card_gap) / (float)max_cards;
    const float card_h2 = sy(168.0f);
    const int total = (int)g_games.size();
    int start = (total > max_cards) ? std::clamp(g_selected - 1, 0, total - max_cards) : 0;
    for (int slot = 0; slot < max_cards && (start + slot) < total; ++slot) {
      const float cx = pad_x + slot * (card_w + card_gap);
      if (hits(cx, cards_y - sy(6.0f), card_w, card_h2 + sy(6.0f))) {
        const int idx = start + slot;
        return (idx == g_selected) ? ui_click{ui_click_type::play, idx}
                                   : ui_click{ui_click_type::select_game, idx};
      }
    }
  } else if (g_screen == UI_LIBRARY) {
    const float full_h = g_h - top_y - sy(54.0f);
    const float left_w = full_w * 0.25f;
    const float right_x = pad_x + left_w + gap;
    const float right_w = full_w - left_w - gap;
    for (int i = 0; i < 2; ++i) {
      if (hits(pad_x + sx(18.0f), top_y + sy(96.0f + i * 46.0f),
               left_w - sx(36.0f), sy(38.0f))) {
        g_lib_filter = i;
        return {ui_click_type::library_filter, i};
      }
    }
    if (hits(pad_x + sx(18.0f), top_y + sy(226.0f), left_w - sx(36.0f), sy(36.0f)))
      return {ui_click_type::rescan_usb, 0};
    if (hits(pad_x + sx(18.0f), top_y + sy(270.0f), left_w - sx(36.0f), sy(36.0f)))
      return {ui_click_type::pick_usb_folder, 0};
    if (hits(pad_x + sx(18.0f), top_y + sy(314.0f), left_w - sx(36.0f), sy(36.0f)))
      return {ui_click_type::tab, UI_TOOLS};
    if (hits(pad_x + sx(18.0f), top_y + sy(358.0f), left_w - sx(36.0f), sy(36.0f)))
      return {ui_click_type::tab, UI_STEAM};

    const float insp_h = sy(196.0f);
    const float by = top_y + insp_h - sy(58.0f);
    const float grid_y = top_y + insp_h + gap;
    const float grid_h = full_h - insp_h - gap;

    if (g_lib_filter == 1) {
      if (!g_usb_items.empty() && hits(right_x + sx(26.0f), by, sx(236.0f), sy(40.0f))) {
        return {ui_click_type::install_usb_item, g_usb_selected};
      }
      if (hits(right_x + sx(276.0f), by, sx(176.0f), sy(40.0f))) {
        return {ui_click_type::rescan_usb, 0};
      }
      if (hits(right_x + sx(466.0f), by, sx(184.0f), sy(40.0f))) {
        return {ui_click_type::pick_usb_folder, 0};
      }
      const float rpad = sx(18.0f);
      const float row_h = sy(56.0f);
      const int max_vis = std::max(1, (int)((grid_h - 2.0f * rpad) / row_h));
      const int start = ((int)g_usb_items.size() > max_vis)
                            ? std::clamp(g_usb_selected - max_vis / 2, 0,
                                         (int)g_usb_items.size() - max_vis)
                            : 0;
      for (int i = start; i < (int)g_usb_items.size() && (i - start) < max_vis; ++i) {
        const float ry = grid_y + rpad + (i - start) * row_h;
        if (hits(right_x + rpad, ry, right_w - 2.0f * rpad, row_h - sy(6.0f))) {
          const bool same = (i == g_usb_selected);
          g_usb_selected = i;
          return {same ? ui_click_type::install_usb_item : ui_click_type::select_usb_item, i};
        }
      }
      return {ui_click_type::none, 0};
    }

    if (hits(right_x + sx(26.0f), by, sx(152.0f), sy(40.0f))) {
      return {ui_click_type::play, g_selected};
    }
    if (hits(right_x + sx(190.0f), by, sx(168.0f), sy(40.0f))) {
      return {ui_click_type::cycle_exe, g_selected};
    }
    if (hits(right_x + sx(370.0f), by, sx(184.0f), sy(40.0f))) {
      return {ui_click_type::cycle_input, g_selected};
    }
    if (hits(right_x + sx(566.0f), by, sx(184.0f), sy(40.0f))) {
      const bool ext = !g_games.empty() && g_selected >= 0 &&
                       g_selected < (int)g_games.size() &&
                       g_games[g_selected].is_external;
      return {ext ? ui_click_type::install_usb_game : ui_click_type::delete_game, g_selected};
    }
    if (hits(right_x + sx(762.0f), by, sx(188.0f), sy(40.0f))) {
      return {ui_click_type::cycle_mods, g_selected};
    }
    const int cols = 4;
    const float gpad = sx(18.0f), cgap = sx(16.0f);
    const float cw = (right_w - 2.0f * gpad - (cols - 1) * cgap) / (float)cols;
    const float ch = cw / 1.92f;
    const int vis_rows = std::max(1, (int)((grid_h - 2.0f * gpad + cgap) / (ch + cgap)));
    const float scroll =
        motion::enabled(motion::scrolling)
            ? std::clamp(library_scroll.pos, 0.f,
                         float(std::max(0, (int(g_games.size()) + cols - 1) / cols - vis_rows)))
            : float(std::max(0, (g_selected / cols) - vis_rows + 1));
    const int start_row = int(scroll);
    for (int i = start_row * cols; i < (int)g_games.size(); ++i) {
      const int r = (i / cols) - start_row, c = i % cols;
      if (r > vis_rows)
        break;
      const float cx = right_x + gpad + c * (cw + cgap);
      const float cy = grid_y + gpad + ((i / cols) - scroll) * (ch + cgap);
      if (y >= grid_y + gpad - sc(4) && y < grid_y + grid_h && hits(cx, cy, cw, ch)) {
        return (i == g_selected) ? ui_click{ui_click_type::play, i}
                                 : ui_click{ui_click_type::select_game, i};
      }
    }
  } else if (g_screen == UI_STEAM) {
    const steam_screen_layout l = get_steam_layout();
    if (g_detail_open) {
      if (hits(l.det_act_x, l.det_act_y, l.det_act_w, l.det_act_h)) {
        g_detail_btn = 0;
        if (g_detail_buy_qr) return {ui_click_type::steam_refresh, 0};
        const bool owned_in_lib = std::any_of(
            g_steam_library.begin(), g_steam_library.end(),
            [](const ui_steam_item& it) {
              return it.app_id == g_detail_app_id && g_detail_app_id != 0;
            });
        if (owned_in_lib || !g_detail_from_store) {
          return {ui_click_type::steam_action,
                  static_cast<int>(g_detail_app_id)};
        }
        g_detail_buy_qr = true;
        g_detail_btn = 0;
        ui_sfx_confirm();
        return {ui_click_type::select_steam, 0};
      }
      if (hits(l.det_back_x, l.det_back_y, l.det_back_w, l.det_back_h)) {
        ui_steam_back();
        return {ui_click_type::select_steam, 0};
      }
      if (!hits(l.det_x, l.det_y, l.det_w, l.det_h)) {
        g_detail_buy_qr = false;
        g_detail_open = false;
        g_steam_focus = steam_focus_zone::content;
        ui_sfx_back();
        return {ui_click_type::select_steam, 0};
      }
      return {ui_click_type::none, 0};
    }

    if (g_steam_panel != steam_panel::none) {
      if (hits(l.cnt_x+l.cnt_w-sx(122),l.cnt_y+sy(12),sx(102),sy(34))) {
        ui_steam_back();
        return {ui_click_type::none, 0};
      }
      if (steam_social_can_link() &&
          hits(l.cnt_x+sx(20),l.cnt_y+sy(116),sx(212),sy(42)))
        return steam_social_open_link();
      if (g_steam_panel == steam_panel::search && hits(l.cnt_x,l.cnt_y,l.cnt_w,l.cnt_h)) {
        if (hits(l.cnt_x+sx(20),l.cnt_y+sy(62),l.cnt_w-sx(40),sy(44))) {
          g_search_editing = true;
          g_panel_row = 0;
        } else if (g_search_editing) {
          for (int i=0; i<=search_key_go; ++i) {
            const auto key=steam_search_key_rect(l,i);
            if (hits(key.x,key.y,key.w,key.h)) {
              g_panel_row=i;
              steam_search_press_key(i);
              break;
            }
          }
        } else {
          const auto items=steam_search_items();
          const int first=steam_panel_first(int(items.size()));
          for (int i=first; i<int(items.size()) && i-first<steam_panel_visible_rows; ++i) {
            if (hits(l.cnt_x+sx(20),steam_panel_row_y(l,i-first),l.cnt_w-sx(40),sy(49))) {
              g_panel_row=i;
              activate_steam_panel();
              break;
            }
          }
        }
        return {ui_click_type::none, 0};
      }
    }

    // Sidebar section & utility rows
    const float ax = l.sb_x + l.sb_pad;
    for (int i=steam_search_row; i<=steam_notifications_row; ++i) {
      if (hits(ax,steam_panel_sidebar_y(l,i),l.sb_inner_w,sy(42))) {
        open_steam_panel(i);
        return {ui_click_type::none, 0};
      }
    }
    for (int i = 0; i < 3; ++i) {
      const float ry = l.nav_y0 + i * (l.nav_h + l.nav_gap);
      if (hits(ax, ry, l.sb_inner_w, l.nav_h)) {
        g_steam_sidebar_idx = i;
        g_steam_focus = steam_focus_zone::sidebar;
        g_steam_panel = steam_panel::none;
        g_search_editing = false;
        select_steam_section(i);
        ui_sfx_move();
        return {ui_click_type::select_steam, i};
      }
    }
    if (g_steam_signed_in) {
      if (hits(ax, l.relink_y, l.sb_inner_w, l.util_h)) {
        g_steam_sidebar_idx = steam_relink_row;
        g_steam_panel = steam_panel::none;
        g_steam_focus = steam_focus_zone::sidebar;
        g_steam_relink_modal = true;
        return {ui_click_type::steam_qr, 0};
      }
      if (hits(ax, l.signout_y, l.sb_inner_w, l.util_h)) {
        g_steam_sidebar_idx = steam_signout_row;
        g_steam_panel = steam_panel::none;
        g_steam_focus = steam_focus_zone::sidebar;
        return {ui_click_type::steam_sign_out, 0};
      }
    }

    if (g_steam_panel != steam_panel::none) return {ui_click_type::none, 0};

    const bool qr_active =
        (g_qr_size > 0 && g_qr_text.find("s.team") != std::string::npos);
    const bool show_signin_panel =
        (!g_steam_signed_in && g_steam_section == steam_section::library) ||
        (g_steam_relink_modal && qr_active);
    if (show_signin_panel) {
      if (!qr_active &&
          hits(l.qr_retry_x, l.qr_retry_y, l.qr_retry_w, l.qr_retry_h)) {
        return {ui_click_type::steam_qr, 0};
      }
      if (g_steam_relink_modal &&
          !hits(l.qr_panel_x, l.qr_panel_y, l.qr_panel_w, l.qr_panel_h)) {
        g_steam_relink_modal = false;
        ui_sfx_back();
        return {ui_click_type::select_steam, 0};
      }
      return {ui_click_type::none, 0};
    }

    if (g_steam_section == steam_section::library) {
      const int total = static_cast<int>(g_steam_library.size());
      const int sel_clamped =
          total > 0 ? std::clamp(g_steam_selected, 0, total - 1) : 0;
      const int total_rows = (total + l.lib_cols - 1) / l.lib_cols;
      const int sel_row = sel_clamped / l.lib_cols;
      const int start_row = (total_rows > l.lib_vis_rows)
                                ? std::clamp(sel_row - l.lib_vis_rows + 1, 0,
                                             total_rows - l.lib_vis_rows)
                                : 0;
      for (int i = start_row * l.lib_cols; i < total; ++i) {
        const int r = (i / l.lib_cols) - start_row;
        const int c = i % l.lib_cols;
        if (r >= l.lib_vis_rows) break;
        const float cx = l.cnt_x + c * (l.lib_card_w + l.lib_gap);
        const float cy = l.cnt_y + r * l.lib_row_pitch;
        if (hits(cx, cy, l.lib_card_w, l.lib_card_h + l.lib_label_h)) {
          g_steam_selected = i;
          open_steam_detail_from_library(g_steam_library[i]);
          return {ui_click_type::select_steam, i};
        }
      }
    } else if (g_steam_section == steam_section::store) {
      for (int i = 0; i < 3; ++i) {
        const float fx = l.cnt_x + i * (l.chip_w + l.chip_gap);
        if (hits(fx, l.chip_y, l.chip_w, l.chip_h)) {
          const bool retry = (i == g_store_category);
          g_store_category = i;
          g_store_row = -1;
          g_steam_focus = steam_focus_zone::content;
          ensure_store_category_loaded(i, retry);
          ui_sfx_move();
          return {ui_click_type::select_steam, i};
        }
      }
      std::vector<steam_store_item> items;
      {
        std::lock_guard<std::mutex> lk(g_store_mu);
        items = g_store_cats[g_store_category].items;
      }
      const int total = static_cast<int>(items.size());
      const int sel_clamped =
          total > 0 ? std::clamp(g_store_row, 0, total - 1) : 0;
      const int start_row =
          (total > l.store_vis_rows)
              ? std::clamp(sel_clamped - l.store_vis_rows / 2, 0,
                           total - l.store_vis_rows)
              : 0;
      for (int i = start_row; i < total && (i - start_row) < l.store_vis_rows;
           ++i) {
        const float ry = l.store_y0 + (i - start_row) * l.store_pitch;
        if (hits(l.cnt_x, ry, l.cnt_w, l.store_row_h)) {
          g_store_row = i;
          auto si = items[i];
          sync_store_item_with_library(si);
          open_steam_detail_from_store(si);
          return {ui_click_type::select_steam, i};
        }
      }
    } else {
      const auto dls = get_active_steam_downloads();
      const int total = static_cast<int>(dls.size());
      const int sel_clamped =
          total > 0 ? std::clamp(g_dl_selected, 0, total - 1) : 0;
      const int start_row =
          (total > l.dl_vis_rows)
              ? std::clamp(sel_clamped - l.dl_vis_rows / 2, 0,
                           total - l.dl_vis_rows)
              : 0;
      for (int i = start_row; i < total && (i - start_row) < l.dl_vis_rows;
           ++i) {
        const float ry = l.dl_y0 + (i - start_row) * l.dl_pitch;
        const float btn_x = l.cnt_x + l.cnt_w - sx(18.0f) - l.dl_cancel_w;
        const float btn_y = ry + (l.dl_row_h - l.dl_cancel_h) * 0.5f;
        if (hits(btn_x, btn_y, l.dl_cancel_w, l.dl_cancel_h)) {
          g_dl_selected = i;
          g_steam_focus = steam_focus_zone::content;
          return {ui_click_type::steam_action, static_cast<int>(dls[i].app_id)};
        }
        if (hits(l.cnt_x, ry, l.cnt_w, l.dl_row_h)) {
          g_dl_selected = i;
          g_steam_focus = steam_focus_zone::content;
          ui_sfx_move();
          return {ui_click_type::select_steam, i};
        }
      }
    }
  } else if (g_screen == UI_TOOLS) {
    const float left_w = full_w * 0.42f;
    const float right_x = pad_x + left_w + gap;
    const float right_w = full_w - left_w - gap;
    const float sys_h = sy(322.0f);
    const float trow_h = sy(38.0f);
    const float tlist_y = top_y + sy(50.0f);
    const int tmax_vis = std::max(1, (int)((sys_h - sy(62.0f)) / trow_h));
    const int tcount = (int)g_tools.size();
    const int tstart =
        tcount > tmax_vis
            ? std::clamp(g_tool_selected - tmax_vis / 2, 0, tcount - tmax_vis)
            : 0;
    for (int i = tstart; i < tcount && (i - tstart) < tmax_vis; ++i) {
      const float ry = tlist_y + (i - tstart) * trow_h;
      if (hits(right_x + sx(18.0f), ry, right_w - sx(36.0f), trow_h - sy(5.0f))) {
        g_tool_selected = i;
        return {ui_click_type::run_tool, i};
      }
    }
  } else if (g_screen == UI_SETTINGS) {
    const float full_h = g_h - top_y - sy(54.0f);
    const float left_w = full_w * 0.25f;
    const float right_x = pad_x + left_w + gap;
    const float right_w = full_w - left_w - gap;
    if (hits(pad_x + sx(18.0f), top_y + full_h - sy(144.0f),
             left_w - sx(36.0f), sy(40.0f))) {
      return {ui_click_type::reset_settings, 0};
    }
    for (int i = 0; i < static_cast<int>(std::size(k_settings_sections)); ++i) {
      if (hits(pad_x + sx(18.0f), top_y + sy(116.0f + 48.0f * i),
               left_w - sx(36.0f), sy(40.0f))) {
        return {ui_click_type::select_settings_section, k_settings_sections[i].rows.front()};
      }
    }
    const float row_h = sy(58.0f);
    const auto& group = k_settings_sections[selected_settings_section()];
    int slot = 0;
    for (int i : group.rows) {
      if (i >= static_cast<int>(g_set_rows.size())) continue;
      const float ry = top_y + sy(90.0f) + slot++ * row_h;
      if (hits(right_x + sx(20.0f), ry, right_w - sx(40.0f), row_h - sy(6.0f))) {
        return {ui_click_type::select_setting, i};
      }
    }
  }
  return {ui_click_type::none, 0};
}

#ifdef TRT_DASHBOARD_MOTION_VISUAL_TEST
#include "../../tests/dashboard_motion_visual.inl"
#endif
// ===========================================================================
// In-game overlay menu (F9 / View+Menu / POST /api/overlay).
//
// Rendering model: the overlay is composited into the guest's backbuffer
// from the Present hook (ui_overlay_composite, called by bridge_d3d after
// the host prepare step has the guest frame in the backbuffer), so it
// tracks the game's own frame rate with zero extra presents. If the guest
// stops presenting (paused/menu-parked), the main loop keeps the menu
// alive at a throttled rate through ui_overlay_composite_fallback. Both
// paths serialize on g_overlay_draw_mu and share overlay_draw_locked().
// The guest is never suspended; input isolation lives in trt (input.cpp).
// ===========================================================================

struct overlay_layout {
  float px, py, pw, ph, row_x, row_y0, row_w, row_h;
  int first_row;  // switch-game scroll window
  int vis_rows;   // switch-game visible rows
};

static overlay_layout get_overlay_layout() {
  overlay_layout L{};
  L.pw = sx(900.0f);
  float ph = sy(392.0f);
  if (g_overlay.page == overlay_page::steam) ph = sy(430.0f);
  if (g_overlay.page == overlay_page::switch_game) ph = sy(560.0f);
  // TFX page: 5 value rows (106 + 5*56 = 386) plus the footer line.
  if (g_overlay.page == overlay_page::tfx) ph = sy(440.0f);
  const float max_ph = g_h - sy(36.0f);
  if (ph > max_ph) ph = max_ph;
  L.ph = ph;
  L.px = (g_w - L.pw) * 0.5f;
  L.py = (g_h - L.ph) * 0.5f;
  L.row_x = L.px + sx(24.0f);
  L.row_w = L.pw - sx(48.0f);
  L.row_y0 = L.py + sy(106.0f);
  L.row_h = sy(56.0f);
  L.vis_rows = 7;
  const int n = (int)g_games.size();
  int first = g_overlay.game_sel - 3;
  if (first < 0) first = 0;
  const int max_first = n > L.vis_rows ? n - L.vis_rows : 0;
  if (first > max_first) first = max_first;
  L.first_row = first;
  return L;
}

static void draw_overlay() {
  const ULONGLONG now = GetTickCount64();
  float t = 1.0f;
  if (g_overlay_open_ms)
    t = std::clamp((float)(now - g_overlay_open_ms) / 160.0f, 0.0f, 1.0f);
  const overlay_layout L = get_overlay_layout();

  // Scrim over the live guest frame (alpha follows the open animation).
  ID2D1SolidColorBrush* dim = nullptr;
  g_ctx->CreateSolidColorBrush(D2D1::ColorF(0.03f, 0.03f, 0.05f, 0.66f * t),
                               &dim);
  if (dim) {
    g_ctx->FillRectangle(D2D1::RectF(0, 0, g_w, g_h), dim);
    dim->Release();
  }
  const float scale = 0.96f + 0.04f * t;
  g_ctx->SetTransform(D2D1::Matrix3x2F::Scale(D2D1::SizeF(scale, scale),
                                              D2D1::Point2F(g_w * 0.5f, g_h * 0.5f)));

  draw_surface(L.px, L.py, L.pw, L.ph, 26.0f, false);
  stroke_rrect(L.px, L.py, L.pw, L.ph, sc(26.0f), g_br_accent, sc(1.6f));

  // Header: game name (left), guest FPS (right), session clock (subline).
  const std::wstring gname =
      g_island_running_game.empty() ? std::wstring(L"Game") : g_island_running_game;
  text_out(g_f_h2, L.px + sx(28.0f), L.py + sy(18.0f), L.pw * 0.62f, sy(36.0f),
           gname.c_str(), g_br_white);
  const float fps = g_overlay_fps > 0.5f
                        ? g_overlay_fps
                        : (g_fps > 0.5f ? g_fps : 60.0f);
  wchar_t perf[64];
  swprintf(perf, 64, L"%.0f FPS", fps);
  text_out(g_f_nav, L.px + L.pw - sx(228.0f), L.py + sy(22.0f), sx(200.0f),
           sy(30.0f), perf, g_br_accent, DWRITE_TEXT_ALIGNMENT_TRAILING);
  const ULONGLONG secs =
      g_session_start_ms ? (now - g_session_start_ms) / 1000 : 0;
  wchar_t sub[96];
  swprintf(sub, 96, L"TIRAMISU OVERLAY  -  Session %llu:%02llu", secs / 60,
           secs % 60);
  text_out(g_f_small, L.px + sx(28.0f), L.py + sy(56.0f), L.pw - sx(56.0f),
           sy(22.0f), sub, g_br_accent);
  g_ctx->DrawLine({L.px + sx(28.0f), L.py + sy(90.0f)},
                  {L.px + L.pw - sx(28.0f), L.py + sy(90.0f)}, g_br_border,
                  sc(1.0f));

  auto draw_row = [&](int slot, const wchar_t* label, bool selected,
                      bool chevron) {
    const float ry = L.row_y0 + slot * L.row_h;
    const float rh = L.row_h - sy(8.0f);
    if (selected) {
      draw_primary_control(L.row_x, ry, L.row_w, rh);
      text_out(g_f_body, L.row_x + sx(20.0f), ry, L.row_w - sx(40.0f), rh,
               label, g_br_ink, DWRITE_TEXT_ALIGNMENT_LEADING,
               DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      if (chevron)
        text_out(g_f_nav, L.row_x + sx(20.0f), ry, L.row_w - sx(40.0f), rh,
                 L">", g_br_ink, DWRITE_TEXT_ALIGNMENT_TRAILING,
                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    } else {
      fill_rrect(L.row_x, ry, L.row_w, rh, rh * 0.5f, g_br_pill_bg);
      text_out(g_f_body, L.row_x + sx(20.0f), ry, L.row_w - sx(40.0f), rh,
               label, g_br_sub, DWRITE_TEXT_ALIGNMENT_LEADING,
               DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      if (chevron)
        text_out(g_f_nav, L.row_x + sx(20.0f), ry, L.row_w - sx(40.0f), rh,
                 L">", g_br_dim, DWRITE_TEXT_ALIGNMENT_TRAILING,
                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
  };

  // A row with its current value trailing on the right — the TFX page's
  // shape. The value is passed in already read from the live settings by
  // the caller; nothing here caches a setting.
  auto draw_value_row = [&](int slot, const wchar_t* label, const wchar_t* value,
                            bool selected) {
    const float ry = L.row_y0 + slot * L.row_h;
    const float rh = L.row_h - sy(8.0f);
    if (selected) {
      draw_primary_control(L.row_x, ry, L.row_w, rh);
      text_out(g_f_body, L.row_x + sx(20.0f), ry, L.row_w - sx(40.0f), rh,
               label, g_br_ink, DWRITE_TEXT_ALIGNMENT_LEADING,
               DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      text_out(g_f_nav, L.row_x + sx(20.0f), ry, L.row_w - sx(40.0f), rh,
               value, g_br_ink, DWRITE_TEXT_ALIGNMENT_TRAILING,
               DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    } else {
      fill_rrect(L.row_x, ry, L.row_w, rh, rh * 0.5f, g_br_pill_bg);
      text_out(g_f_body, L.row_x + sx(20.0f), ry, L.row_w - sx(40.0f), rh,
               label, g_br_sub, DWRITE_TEXT_ALIGNMENT_LEADING,
               DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      text_out(g_f_nav, L.row_x + sx(20.0f), ry, L.row_w - sx(40.0f), rh,
               value, g_br_white, DWRITE_TEXT_ALIGNMENT_TRAILING,
               DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
  };

  if (g_overlay.page == overlay_page::root) {
    static const wchar_t* k_labels[overlay_state::k_root_items] = {
        L"Resume", L"Switch Game", L"Steam", L"TFX", L"Tiramisu Home"};
    for (int i = 0; i < overlay_state::k_root_items; ++i)
      draw_row(i, k_labels[i], g_overlay.root_sel == i,
               i == 1 || i == 2 || i == 3);
  } else if (g_overlay.page == overlay_page::tfx) {
    // Every value is read live on every draw: the present path re-reads the
    // settings per present, so a row can never show a stale value after the
    // F6/F7 hotkeys or the web dashboard changed the same knob.
    static const wchar_t* k_modes[4] = {L"Auto", L"FSR1", L"Integer", L"RCAS"};
    static const wchar_t* k_frame_gens[3] = {L"Off", L"Auto", L"On"};
    const int mode = std::clamp(trt_settings_tfx_mode_int(), 0, 3);
    const int frame_gen = std::clamp(trt_settings_tfx_frame_gen_int(), 0, 2);
    const int w = trt_settings_tfx_internal_width_int();
    const int h = trt_settings_tfx_internal_height_int();
    wchar_t res[32];
    if (w <= 0 || h <= 0) {
      wcscpy(res, L"Native");  // 0x0 = the guest's own backbuffer size
    } else if (w == 1280 && h == 720) {
      wcscpy(res, L"720p");
    } else if (w == 960 && h == 540) {
      wcscpy(res, L"540p");
    } else if (w == 1920 && h == 1080) {
      wcscpy(res, L"1080p");
    } else {
      swprintf(res, 32, L"%dx%d", w, h);
    }
    wchar_t sharp[16];
    swprintf(sharp, 16, L"%d",
             std::clamp(trt_settings_tfx_sharpness_int(), 0, 100));
    draw_value_row(k_tfx_row_upscale, L"Upscale",
                   trt_settings_tfx_upscale_int() ? L"On" : L"Off",
                   g_overlay.tfx_sel == k_tfx_row_upscale);
    draw_value_row(k_tfx_row_frame_gen, L"Frame Gen", k_frame_gens[frame_gen],
                   g_overlay.tfx_sel == k_tfx_row_frame_gen);
    draw_value_row(k_tfx_row_mode, L"Mode", k_modes[mode],
                   g_overlay.tfx_sel == k_tfx_row_mode);
    draw_value_row(k_tfx_row_internal_res, L"Internal Res", res,
                   g_overlay.tfx_sel == k_tfx_row_internal_res);
    draw_value_row(k_tfx_row_sharpness, L"Sharpness", sharp,
                   g_overlay.tfx_sel == k_tfx_row_sharpness);
  } else if (g_overlay.page == overlay_page::switch_game) {
    const int n = (int)g_games.size();
    if (n == 0) {
      text_out(g_f_body, L.row_x + sx(20.0f), L.row_y0, L.row_w - sx(40.0f),
               sy(30.0f), L"No games on the shelf", g_br_sub);
    }
    for (int j = 0; j < L.vis_rows && L.first_row + j < n; ++j) {
      const int gi = L.first_row + j;
      draw_row(j, g_games[(size_t)gi].name.c_str(),
               g_overlay.game_sel == gi, false);
    }
  } else {  // steam page: read-only account summary
    float y = L.row_y0;
    const float tx = L.row_x + sx(20.0f);
    const float tw = L.row_w - sx(40.0f);
    if (g_steam_signed_in) {
      wchar_t who[160];
      swprintf(who, 160, L"Signed in as %s",
               g_steam_persona.empty() ? L"Steam user" : g_steam_persona.c_str());
      text_out(g_f_body, tx, y, tw, sy(30.0f), who, g_br_white);
      y += sy(38.0f);
      wchar_t lib[96];
      swprintf(lib, 96, L"Library - %d games", (int)g_steam_library.size());
      text_out(g_f_small, tx, y, tw, sy(24.0f), lib, g_br_sub);
      y += sy(44.0f);
      const auto dls = get_active_steam_downloads();
      if (dls.empty()) {
        text_out(g_f_small, tx, y, tw, sy(24.0f), L"No active downloads",
                 g_br_dim);
      } else {
        int shown = 0;
        for (const auto& dl : dls) {
          if (shown++ >= 3) break;
          text_out(g_f_small, tx, y, tw, sy(22.0f), dl.title.c_str(),
                   g_br_white);
          const float pct = std::clamp(dl.download_pct, 0.0f, 1.0f);
          fill_rrect(tx, y + sy(24.0f), tw, sy(10.0f), sy(5.0f), g_br_pill_bg);
          if (pct > 0.001f)
            fill_rrect(tx, y + sy(24.0f), tw * pct, sy(10.0f), sy(5.0f),
                       g_br_accent);
          y += sy(48.0f);
        }
      }
    } else {
      text_out(g_f_body, tx, y, tw, sy(30.0f), L"Not signed in", g_br_white);
      y += sy(38.0f);
      text_out(g_f_small, tx, y, tw, sy(48.0f),
               L"Sign in from the Steam tab to see your account, library and "
               L"downloads here.",
               g_br_dim);
    }
  }

  const wchar_t* footer =
      g_overlay.page == overlay_page::tfx
          ? L"Left / Right: adjust value  -  F9 or View+Menu to close  -  "
            L"B / Esc: Back"
          : L"F9 or View+Menu to close  -  B / Esc: Back";
  text_out(g_f_small, L.px, L.py + L.ph - sy(38.0f), L.pw, sy(22.0f), footer,
           g_br_dim, DWRITE_TEXT_ALIGNMENT_CENTER);
  g_ctx->SetTransform(D2D1::Matrix3x2F::Identity());
}

// Caller holds g_overlay_draw_mu. Same D2D frame shape as ui_render():
// bind backbuffer 0, draw, restore the previous target.
static void overlay_draw_locked() {
  const ULONGLONG now = GetTickCount64();
  g_overlay_last_draw_ms = now;
  // Guest FPS from the composite cadence (one composite per guest present).
  ++g_overlay_frames;
  if (!g_overlay_fps_ms) g_overlay_fps_ms = now;
  if (now - g_overlay_fps_ms >= 500 && now > g_overlay_fps_ms) {
    g_overlay_fps =
        g_overlay_frames * 1000.0f / (float)(now - g_overlay_fps_ms);
    g_overlay_frames = 0;
    g_overlay_fps_ms = now;
  }
  ID2D1Image* old_target = nullptr;
  g_ctx->GetTarget(&old_target);
  ID2D1Bitmap1* bmp = nullptr;
  IDXGISurface* surf = nullptr;
  // OVERLAY-DIAG (temporary): rate-limited HRESULT report so a live run
  // shows exactly which interop step fails, if any.
  const HRESULT hr_get =
      g_swap->GetBuffer(0, __uuidof(IDXGISurface), (void**)&surf);
  if (SUCCEEDED(hr_get)) {
    D2D1_BITMAP_PROPERTIES1 bp{};
    // The guest may have reformatted the host swapchain (resize path
    // adopts the guest's flip format, e.g. R8G8B8A8_UNORM for Unity).
    // D2D rejects a bitmap whose declared format differs from the
    // surface's real format with E_INVALIDARG, so declare the format
    // the surface actually has (sRGB variants map to their UNORM twin,
    // which is what the flip buffer physically stores).
    DXGI_SURFACE_DESC sdesc{};
    DXGI_FORMAT sfmt = DXGI_FORMAT_B8G8R8A8_UNORM;
    if (SUCCEEDED(surf->GetDesc(&sdesc))) sfmt = sdesc.Format;
    if (sfmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
      sfmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    else if (sfmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
      sfmt = DXGI_FORMAT_B8G8R8A8_UNORM;
    bp.pixelFormat = {sfmt, D2D1_ALPHA_MODE_IGNORE};
    bp.bitmapOptions =
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW;
    bp.dpiX = 96.0f;
    bp.dpiY = 96.0f;
    const HRESULT hr_bmp =
        g_ctx->CreateBitmapFromDxgiSurface(surf, &bp, &bmp);
    if (SUCCEEDED(hr_bmp) && bmp) {
      // Layout space must match the surface actually being drawn: a
      // guest may have resized the host swapchain to its own size
      // (e.g. 1920x1080) while the launcher UI space stays at the
      // supersampled 2880x1620. Adopt the surface size for this draw.
      const float saved_w = g_w, saved_h = g_h;
      if (sdesc.Width && sdesc.Height) {
        g_w = (float)sdesc.Width;
        g_h = (float)sdesc.Height;
      }
      g_ctx->SetTarget(bmp);
      g_ctx->BeginDraw();
      draw_overlay();
      draw_toast_overlay();
      draw_vector_cursor();
      g_ctx->EndDraw();
      g_w = saved_w;
      g_h = saved_h;
      bmp->Release();
    }
    surf->Release();
    g_ctx->SetTarget(old_target);
  }
  if (old_target) old_target->Release();
}

void ui_overlay_set_open(bool open) {
  std::lock_guard<std::mutex> lk(g_overlay_draw_mu);
  if (open) {
    if (g_overlay.open_menu()) {
      g_overlay_open_ms = GetTickCount64();
      g_overlay_fps_ms = 0;
      g_overlay_frames = 0;
      g_overlay_fps = 0.0f;
      g_overlay.set_game_count((int)g_games.size());
    }
  } else {
    g_overlay.close();
  }
}

bool ui_overlay_is_open() {
  std::lock_guard<std::mutex> lk(g_overlay_draw_mu);
  return g_overlay.open;
}

void ui_overlay_nav(int delta) {
  std::lock_guard<std::mutex> lk(g_overlay_draw_mu);
  g_overlay.nav(delta);
}

// The TFX rows model their values from the live settings: refresh the
// snapshot right before the state machine cycles it, so a knob changed
// outside the overlay (F6/F7 hotkeys, web dashboard, TV dashboard) is never
// clobbered from a stale copy. The drawn rows read the getters themselves;
// this copy only carries the cycled result back to main.cpp, which writes it
// through the settings API.
static void overlay_sync_tfx() {
  // Caller holds g_overlay_draw_mu (overlay_activate_synced /
  // ui_overlay_adjust take it); the set_tfx below mutates g_overlay.
  overlay_tfx_values v;
  v.upscale = trt_settings_tfx_upscale_int() != 0;
  v.mode = trt_settings_tfx_mode_int();
  v.frame_gen = trt_settings_tfx_frame_gen_int();
  v.internal_w = trt_settings_tfx_internal_width_int();
  v.internal_h = trt_settings_tfx_internal_height_int();
  v.sharpness = trt_settings_tfx_sharpness_int();
  g_overlay.set_tfx(v);
}

static overlay_action overlay_activate_synced() {
  // Caller holds g_overlay_draw_mu (ui_overlay_activate /
  // ui_overlay_click take it); the activate() below reads g_overlay.
  // No lock here: locking again would deadlock the TFX click path,
  // which calls this while already holding the mutex.
  overlay_sync_tfx();
  return g_overlay.activate();
}

overlay_action ui_overlay_activate() {
  std::lock_guard<std::mutex> lk(g_overlay_draw_mu);
  return overlay_activate_synced();
}

overlay_action ui_overlay_adjust(int delta) {
  std::lock_guard<std::mutex> lk(g_overlay_draw_mu);
  if (!g_overlay.open) return overlay_action::none;
  overlay_sync_tfx();
  return g_overlay.adjust(delta);
}

int ui_overlay_tfx_row() {
  std::lock_guard<std::mutex> lk(g_overlay_draw_mu);
  return g_overlay.tfx_sel;
}

overlay_tfx_values ui_overlay_tfx_values() {
  std::lock_guard<std::mutex> lk(g_overlay_draw_mu);
  return g_overlay.tfx;
}

bool ui_overlay_back() {
  std::lock_guard<std::mutex> lk(g_overlay_draw_mu);
  if (!g_overlay.open) return false;
  return g_overlay.back();
}

std::string ui_overlay_selected_game_key() {
  std::lock_guard<std::mutex> lk(g_overlay_draw_mu);
  const int i = g_overlay.game_sel;
  if (i < 0 || i >= (int)g_games.size()) return {};
  return g_games[(size_t)i].key_utf8;
}

overlay_action ui_overlay_click(int x, int y) {
  std::lock_guard<std::mutex> lk(g_overlay_draw_mu);
  if (!g_overlay.open) return overlay_action::none;
  // Hit-test in the same space the composite drew in: the live
  // swapchain size, which a guest may have resized.
  const float saved_w = g_w, saved_h = g_h;
  if (g_swap) {
    DXGI_SWAP_CHAIN_DESC1 scd{};
    if (SUCCEEDED(g_swap->GetDesc1(&scd)) && scd.Width && scd.Height) {
      g_w = (float)scd.Width;
      g_h = (float)scd.Height;
    }
  }
  const overlay_layout L = get_overlay_layout();
  g_w = saved_w;
  g_h = saved_h;
  auto hits = [x, y](float l, float t, float w, float h) {
    return x >= l && y >= t && x < l + w && y < t + h;
  };
  if (g_overlay.page == overlay_page::root) {
    for (int i = 0; i < overlay_state::k_root_items; ++i) {
      const float ry = L.row_y0 + i * L.row_h;
      if (hits(L.row_x, ry, L.row_w, L.row_h - sy(8.0f))) {
        g_overlay.root_sel = i;
        return g_overlay.activate();
      }
    }
  } else if (g_overlay.page == overlay_page::switch_game) {
    const int n = (int)g_games.size();
    for (int j = 0; j < L.vis_rows && L.first_row + j < n; ++j) {
      const float ry = L.row_y0 + j * L.row_h;
      if (hits(L.row_x, ry, L.row_w, L.row_h - sy(8.0f))) {
        g_overlay.game_sel = L.first_row + j;
        return g_overlay.activate();
      }
    }
  } else if (g_overlay.page == overlay_page::tfx) {
    // A click on a TFX row does exactly what A does: select it, cycle its
    // value, report tfx_changed so main.cpp applies it to the settings.
    for (int i = 0; i < overlay_state::k_tfx_rows; ++i) {
      const float ry = L.row_y0 + i * L.row_h;
      if (hits(L.row_x, ry, L.row_w, L.row_h - sy(8.0f))) {
        g_overlay.tfx_sel = i;
        return overlay_activate_synced();
      }
    }
  }
  return overlay_action::none;
}

// Present-hook path: runs on the guest thread right after the host prepare
// step has the guest frame in the backbuffer, before the real Present.
void ui_set_swapchain(void* swapchain_v) {
  std::lock_guard<std::mutex> lk(g_overlay_draw_mu);
  auto* next = static_cast<IDXGISwapChain1*>(swapchain_v);
  if (g_swap == next) return;
  if (g_swap) { g_swap->Release(); g_swap = nullptr; }
  g_swap = next;
  if (g_swap) g_swap->AddRef();
}

void ui_overlay_composite() {
  if (!g_overlay.open || !g_ctx || !g_swap) return;
  std::lock_guard<std::mutex> lk(g_overlay_draw_mu);
  if (!g_overlay.open) return;
  overlay_draw_locked();
}

// Main-loop path for guests that stop presenting while the menu is open.
void ui_overlay_composite_fallback() {
  if (!g_overlay.open || !g_ctx || !g_swap) return;
  if (GetTickCount64() - g_overlay_last_draw_ms < 66) return;
  std::lock_guard<std::mutex> lk(g_overlay_draw_mu);
  if (!g_overlay.open) return;
  if (GetTickCount64() - g_overlay_last_draw_ms < 66) return;
  overlay_draw_locked();
}

void ui_render() {
#ifdef TRT_DASHBOARD_MOTION_VISUAL_TEST
  if (g_ctx && g_swap && !g_quick_menu)
    compare_dashboard_interactions();
#endif
  if (!g_ctx || !g_swap) return;
  const ULONGLONG now_ms = GetTickCount64();
  const float dt = (g_last_frame_ms != 0 && now_ms > g_last_frame_ms)
                       ? std::clamp((float)(now_ms - g_last_frame_ms) * 0.001f,
                                    0.001f, 0.05f)
                       : 0.016f;
  g_last_frame_ms = now_ms;
  motion::delta = dt;
  ripple_time += dt;
  if (g_controller_active) {
    motion::pointer_x = (g_screen == UI_SHELF || g_screen == UI_LIBRARY)
                            ? (.125f + .25f * (std::max(0, g_selected) % 4))
                            : (.1f + .2f * std::min(4, int(g_screen)));
    motion::pointer_y = g_screen == UI_LIBRARY ? .69f : .42f;
  } else {
    motion::pointer_x = std::clamp(g_ptr_x / g_w, 0.f, 1.f);
    motion::pointer_y = std::clamp(g_ptr_y / g_h, 0.f, 1.f);
  }
  if (motion::enabled(motion::morph))
    tab_morph.step(1.f, dt, motion::session.current());
  g_anim_time += dt;
  if (motion::reduced()) {
    g_hero_xfade_t = 1.0f;
  } else if (g_hero_xfade_t < 1.0f) {
    g_hero_xfade_t = std::min(1.0f, g_hero_xfade_t + dt / 0.34f);
  }
  {
    std::lock_guard<std::mutex> lk(g_toast_mu);
    if (g_toast_ttl > 0.0f) {
      g_toast_ttl -= dt;
      if (g_toast_ttl < 0.0f) g_toast_ttl = 0.0f;
    }
  }

  // Upload optional video before opening the dashboard's draw batch. Retain
  // one texture and only copy pixels when the decoder advances.
  unsigned boot_w = 0, boot_h = 0;
  uint64_t boot_version = 0;
  float boot_opacity = 0.0f;
  bool boot_active = boot_anim_get_frame(g_boot_frame_ver, &g_boot_upload,
      &boot_w, &boot_h, &boot_version, &boot_opacity);
  if (boot_active && g_boot_frame_ver != boot_version) {
    HRESULT upload;
    if (g_boot_bmp && g_boot_bmp->GetPixelSize().width == boot_w &&
        g_boot_bmp->GetPixelSize().height == boot_h) {
      upload = g_boot_bmp->CopyFromMemory(nullptr, g_boot_upload.data(), boot_w * 4);
    } else {
      if (g_boot_bmp) g_boot_bmp->Release();
      g_boot_bmp = nullptr;
      const auto props = D2D1::BitmapProperties(
          D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
      upload = g_ctx->CreateBitmap(D2D1::SizeU(boot_w, boot_h), g_boot_upload.data(),
                                   boot_w * 4, props, &g_boot_bmp);
    }
    if (SUCCEEDED(upload) && g_boot_bmp) {
      g_boot_frame_ver = boot_version;
    } else {
      log_line("boot_anim: bitmap upload failed; showing the dashboard");
      boot_anim_skip();
      boot_active = false;
    }
  }
  if (!boot_active && (g_boot_bmp || !g_boot_upload.empty())) {
    if (g_boot_bmp) g_boot_bmp->Release();
    g_boot_bmp = nullptr;
    g_boot_frame_ver = 0;
    std::vector<uint8_t>().swap(g_boot_upload);
  }

  ID2D1Image* old_target = nullptr;
  g_ctx->GetTarget(&old_target);
  ID2D1Bitmap1* bmp = nullptr;
  IDXGISurface* surf = nullptr;
  if (SUCCEEDED(g_swap->GetBuffer(0, __uuidof(IDXGISurface), (void**)&surf))) {
    D2D1_BITMAP_PROPERTIES1 bp{};
    bp.pixelFormat = {DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE};
    bp.bitmapOptions =
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW;
    bp.dpiX = 96.0f;
    bp.dpiY = 96.0f;
    if (FAILED(g_ctx->CreateBitmapFromDxgiSurface(surf, &bp, &bmp)) || !bmp) {
      surf->Release();
      if (old_target) old_target->Release();
      return;
    }
    g_ctx->SetTarget(bmp);
    g_ctx->BeginDraw();
    t_host_draw = true;

    // Hold the dashboard entrance choreography at t=0 while the boot animation
    // is opaque, then trigger the smooth staggered drop-in the exact moment the
    // boot animation begins dissolving (or is skipped)!
    if (boot_active && boot_opacity >= 0.995f) {
      g_boot_was_active = true;
      g_intro_t = 0.0f;
      g_tab_t = 0.0f;
    } else {
      if (g_boot_was_active) {
        g_boot_was_active = false;
        g_intro_t = 0.0f;
        g_tab_t = 0.0f;
      }
      g_intro_t = std::min(10.0f, g_intro_t + dt);
      g_tab_t = std::min(10.0f, g_tab_t + dt);
    }

    // Draw dashboard underneath whenever boot animation isn't 100% opaque
    // (gives a silky 0.45s crossfade dissolve straight into the choreographed entrance!)
    if (!boot_active || boot_opacity < 0.995f) {
      ui_apply_theme_if_dirty();
      if (g_screen == UI_QUICKMENU) {
        draw_quick_menu();
        draw_toast_overlay();
      } else {
        if (g_screen == UI_STEAM) {
          draw_steam_background();
        } else {
          draw_ambient_background();
        }
        draw_top_navigation();
        {
          page_blur reveal;
          float scale = motion::enabled(motion::morph) ? .94f + .06f * tab_morph.pos : 1.f;
          motion_transform panelMorph(
              D2D1::Matrix3x2F::Scale(scale, scale, {g_w * .5f, g_h * .5f}));
          switch (g_screen) {
            case UI_SHELF:
              draw_home_screen();
              break;
            case UI_LIBRARY: {
              anim_scope tab_a(g_tab_t, 0.00f, 0.38f, 0.0f, sy(22.0f), 0.985f, g_w * 0.5f,
                               g_h * 0.5f);
              if (tab_a.visible)
                draw_library_screen();
              break;
            }
            case UI_STEAM: {
              anim_scope tab_a(g_tab_t, 0.00f, 0.38f, 0.0f, sy(22.0f), 0.985f, g_w * 0.5f,
                               g_h * 0.5f);
              if (tab_a.visible)
                draw_steam_screen();
              break;
            }
            case UI_TOOLS: {
              anim_scope tab_a(g_tab_t, 0.00f, 0.38f, 0.0f, sy(22.0f), 0.985f, g_w * 0.5f,
                               g_h * 0.5f);
              if (tab_a.visible)
                draw_tools_screen();
              break;
            }
            case UI_SETTINGS: {
              anim_scope tab_a(g_tab_t, 0.00f, 0.38f, 0.0f, sy(22.0f), 0.985f, g_w * 0.5f,
                               g_h * 0.5f);
              if (tab_a.visible)
                draw_settings_screen();
              break;
            }
            default:
              draw_home_screen();
              break;
          }
        }
        draw_shared_art();
        draw_motion_overlay();
        {
          anim_scope ov_a(g_intro_t, 0.45f, 0.35f, 0.0f, sy(14.0f));
          if (ov_a.visible && trt_settings_show_sysinfo()) draw_sysinfo_overlay();
        }
        draw_launch_failure_card();
        draw_toast_overlay();
        draw_launch_loader();
        if (g_telemetry_modal) draw_telemetry_modal();
        if (g_update_modal) draw_update_modal();
        if (ui_feedback_visible()) draw_feedback();
        draw_crash_log();
      }
      if (!boot_active) draw_vector_cursor();
    }

    if (boot_active && g_boot_bmp) {
      if (boot_opacity >= 0.995f) g_ctx->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f));
      const D2D1_RECT_F dst{0.0f, 0.0f, g_w, g_h};
      const D2D1_RECT_F src{0.0f, 0.0f, (float)boot_w, (float)boot_h};
      g_ctx->DrawBitmap(g_boot_bmp, &dst, boot_opacity,
                        D2D1_INTERPOLATION_MODE_LINEAR, &src);
    }

    t_host_draw = false;
    const auto drawn = g_ctx->EndDraw();
    static HRESULT last_draw = S_OK;
    if (FAILED(drawn) && drawn != last_draw) {
      char line[120];
      snprintf(line, sizeof(line), "dashboard: D2D EndDraw failed (0x%08lx)", (unsigned long)drawn);
      log_line(line);
    }
    last_draw = drawn;
    bmp->Release();
    surf->Release();
    g_ctx->SetTarget(old_target);
    if (old_target) old_target->Release();
  }
}

} // namespace longan
