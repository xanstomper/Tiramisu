// tiramisu/src/host/ui.h
// Obsidian & Champagne Glassmorphic Xbox Series X|S Dashboard UI.
#ifndef TIRAMISU_UI_H
#define TIRAMISU_UI_H

#include <cstdint>
#include <string>
#include <vector>
#include "dashboard_status.h"
#include "dashboard_console.h"
#include "launch_verdict.h"
#include "vendor/qrcodegen.h"
#include "overlay_state.h"
#include "update_check.h"
#include "ui_controller.h"

namespace longan {

struct ui_game {
  std::wstring name;
  std::wstring exe;
  std::wstring meta;         // e.g. input mode / appid
  std::wstring engine_type;  // Direct3D 11 | Vulkan | Unity | Mono / FNA | ...
  std::string key_utf8;      // UTF-8 game key for cover_art lookup
  bool is_external = false;
  bool win32_readable = true;
  std::wstring source_badge; // e.g. L"USB E: · NTFS" or L"Internal SSD"
  std::wstring mod_badge;    // e.g. L"Mods: 2 active (default)" or L"Mods: vanilla"
  bool has_alternate_exe = false;
};

struct ui_usb_item {
  std::wstring id;
  std::wstring name;
  std::wstring drive_badge;  // e.g. L"E: · NTFS"
  std::wstring kind;         // L"Folder" | L"ZIP" | L"ISO"
  std::wstring size_str;
  bool win32_readable = true;
  bool installed_internal = false;
};

// 5 primary capsule tabs matching the Tiramisu Series X|S dashboard design:
// Home | Library | Steam | Tools (Transfer & Logs) | Settings
enum ui_screen {
  UI_SHELF = 0,     // Home (Hero spotlight + Library/Storage cards + Continue Playing)
  UI_LIBRARY = 1,   // Full cover-art library grid & inspector
  UI_STEAM = 2,     // On-console Steam library, QR auth & native depot downloader
  UI_TOOLS = 3,     // LAN File Transfer + QR Code + System Health + Live Log
  UI_SETTINGS = 4,  // Xbox Console & Runtime Settings
  UI_TAB_COUNT = 5,
  UI_QUICKMENU = UI_TAB_COUNT,  // In-game Steam Community & Quick Overlay
  // Legacy aliases kept so older callers stay readable:
  UI_SETUP = UI_TOOLS,
  UI_LOG = UI_TOOLS
};

struct ui_steam_item {
  std::wstring title;
  unsigned app_id;
  std::wstring size_str;
  bool installed;
  bool downloading;
  bool queued = false;
  float download_pct;
  std::wstring status_str;
  std::wstring install_dir;
};

struct ui_steam_friend {
  std::wstring persona;
  int state;  // 0=Offline, 1=Online, 3=Away, 6=In-Game
  std::wstring game_name;
};

struct ui_steam_ach {
  std::wstring name;
  bool achieved;
  unsigned cur_progress;
  unsigned max_progress;
};

void ui_steam_nav_up();
void ui_steam_nav_down();
void ui_steam_nav_left();
void ui_steam_nav_right();
bool ui_steam_back();
unsigned ui_steam_selected_app();
void ui_steam_cycle_filter(int direction);
void ui_set_steam_account(bool signed_in, uint64_t steamid64,
                          std::wstring persona, std::wstring status_line);
void ui_set_steam_items(std::vector<ui_steam_item> items);
void ui_set_steam_friends(const std::vector<ui_steam_friend>& friends);
void ui_set_steam_social(std::wstring status, bool friends_loaded, bool needs_relink,
                         std::vector<std::wstring> notifications);
bool ui_steam_search_typing();
void ui_steam_search_append(uint32_t codepoint);
void ui_steam_search_erase();
void ui_steam_search_submit();
void ui_set_steam_achievements(const std::vector<ui_steam_ach>& achs);
void ui_quick_menu_nav_up();
void ui_quick_menu_nav_down();
int ui_quick_menu_selected();

// Adaptive input mode: when controller_active == true, Xbox controller button
// badges (A/B/X/Y/LB/RB) are drawn on screen; when KBM input is detected,
// controller badges are hidden until controller input resumes.
void ui_set_input_mode(bool controller_active, dashboard_input active_input, controller_battery battery);

// Live mouse/pointer position & visibility for crisp D2D vector cursor
void ui_set_pointer_pos(int x, int y);
void ui_set_cursor_visible(bool visible);
bool ui_can_draw_cursor();
int ui_console_hit(int x, int y);
void ui_console_steam(bool friends);
int ui_settings_step(int direction);
int ui_settings_next_section();
int ui_settings_shortcut();
int ui_settings_prev_section();
settings_nav_action ui_settings_nav_vertical(int dir);
settings_nav_action ui_settings_nav_horizontal(int dir, bool current_row_adjustable);
settings_nav_action ui_settings_nav_activate();
settings_nav_action ui_settings_nav_back();
bool ui_settings_in_sidebar();
void ui_settings_focus_sidebar(bool sidebar);
int ui_settings_selected_row();

// Sleek top-center glassmorphic toast banner (auto-fades after duration_sec)
void ui_toast(std::wstring message, float duration_sec = 3.2f);

// Persistent failed-launch card on Home and Library. Shown when a guest ends
// with a failure and stays until dismissed (or the next launch starts), so a
// failure is still explainable after the 3.6 s toast is gone. host_fault
// means the whole app died with the game. ui_launch_failure_take_dismissed()
// is consumed once by main.cpp to persist the dismissal.
void ui_launch_failure_show(const std::string& game, const std::string& detail,
                            uint32_t code, bool host_fault,
                            const std::string& support_why = std::string(),
                            bool safe_mode_offered = false,
                            bool safe_mode_used = false,
                            int streak_count = 0);
void ui_launch_failure_dismiss();
void ui_launch_failure_clear();  // next launch: hide, do not record a dismissal
bool ui_launch_failure_visible();
bool ui_launch_failure_take_dismissed();
void ui_launch_failure_nav(int delta);
launch_failure_btn ui_launch_failure_focused();
launch_failure_action ui_launch_failure_activate();
void ui_launch_failure_reset_focus(int restore_game_index = -1);
int ui_launch_failure_restore_game();

// Full-screen launch loader: the game's title and shelf art, the real launch
// stage in plain words (launch_stage.h), and a stage-based LAUNCHING bar. Shown
// the moment a launch is requested; holds on the failed stage with the failure
// card's actions (Retry / View log / dismiss) instead of vanishing.
void ui_launch_loader_show(const std::wstring& title, const std::string& art_key);
void ui_launch_loader_hide();
bool ui_launch_loader_visible();
bool ui_launch_loader_failed();

// Full-screen crash report reader the card's View log button opens.
void ui_crash_log_show(std::wstring title, std::vector<std::wstring> lines);
void ui_crash_log_hide();
bool ui_crash_log_visible();
void ui_crash_log_scroll(int delta);

// Real Xbox storage telemetry (from GetDiskFreeSpaceExA)
void ui_set_storage(double used_gb, double total_gb);
void ui_set_usb_devices(std::vector<std::wstring> volume_summaries,
                        std::vector<ui_usb_item> items);
void ui_set_usb_progress(bool installing, float install_pct, std::wstring install_label);
int ui_library_filter();
void ui_library_set_filter(int filter);
int ui_usb_selected();
void ui_usb_nav_up();
void ui_usb_nav_down();

// Live LAN file transfer progress bar telemetry
void ui_set_upload_progress(uint64_t done_bytes, uint64_t total_bytes,
                            std::wstring label);

// Interactive tools on the Tools screen
struct ui_tool_item {
  std::wstring title;
  std::wstring desc;
  std::wstring badge;
};
void ui_set_tools(const std::vector<ui_tool_item>& tools, int selected,
                  std::wstring last_result);
void ui_set_tools_title(std::wstring title);
void ui_tools_move(int dx, int dy);
int ui_tools_selected();
bool ui_tool_expanded();
void ui_tool_expand(bool open);

// One editable setting row on the Settings screen
struct ui_setting {
  wchar_t label[64];
  wchar_t value[64];
  bool is_bool;
  bool is_choice;
  bool is_int;
};

int32_t ui_init(unsigned width, unsigned height, void* d2d_factory_v,
             void* dwrite_factory_v, void* d2d_device_v, void* swapchain_v);
void ui_set_swapchain(void* swapchain_v);
void ui_shutdown();
void ui_return_from_game();
void ui_set_custom_wallpaper_path(const std::string& path);
void ui_set_winter_path(const std::string& path);
void ui_set_home_lineup(const home_lineup& lineup);
void ui_set_games(std::vector<ui_game> games, int selected);
void ui_set_game_selection(int selected);
void ui_set_selected_mod_badge(std::wstring badge);

// Pre-launch verdict badge on Home and Library: "SUPPORTED — ..." /
// "PROBABLY SUPPORTED — ..." / "NOT SUPPORTED — <reason>" / "Not checked
// yet", always with the plain-words reason under it. The line comes from
// launch_verdict_line(); dashboard_shelf.cpp reads the stored verdict once
// per selection and pushes it here. Warn-only: never blocks a launch.
void ui_set_launch_verdict(launch_verdict_label label, std::wstring line,
                           std::wstring reason);
void ui_set_qr(const std::string& qr_text);  // empty = hide QR
void ui_set_setup(const std::vector<std::wstring>& steps, int done_count,
                  bool finished);
void ui_dismiss_first_run();
void ui_set_transfer(std::wstring url, std::wstring status);
void ui_set_control_hint(std::wstring hint);
void ui_set_screen(ui_screen s);
void ui_set_settings(const ui_setting* rows, int count, int selected);
void ui_set_quick_menu(bool visible);
// In-game overlay menu (F9 / View+Menu / POST /api/overlay): a host menu
// drawn over the running guest. The state machine is overlay_state.h;
// ui.cpp draws it, composited into the guest backbuffer from the Present
// hook via ui_overlay_composite(). main.cpp owns the side effects the
// returned actions describe (close, stop guest, launch funnel).
void ui_overlay_set_open(bool open);
bool ui_overlay_is_open();
void ui_overlay_nav(int delta);
overlay_action ui_overlay_activate();
// D-pad Left/Right on the current row: adjusts internal res / sharpness on
// the TFX page, nothing anywhere else (returns overlay_action::none).
overlay_action ui_overlay_adjust(int delta);
bool ui_overlay_back();
std::string ui_overlay_selected_game_key();
overlay_action ui_overlay_click(int x, int y);
// TFX page: which row is selected (a k_tfx_row_* index) and the values the
// state machine cycled for the row that was just activated/adjusted. main.cpp
// applies them through the settings API; the drawn values come from the
// trt_settings_tfx_* getters, never from this snapshot.
int ui_overlay_tfx_row();
overlay_tfx_values ui_overlay_tfx_values();
void ui_overlay_composite();
void ui_overlay_composite_fallback();
void ui_set_running_game(bool running, const std::wstring& name);
void ui_set_fps(float fps);
void ui_set_sysinfo(const std::wstring& info);
void ui_set_log_tail(const std::vector<std::wstring>& lines);
void ui_log_scroll(int delta);
void ui_set_delete_confirm(int game_index);
void ui_set_telemetry_modal(bool visible);
bool ui_telemetry_modal_visible();
void ui_telemetry_modal_select(int index);
int ui_telemetry_modal_selected();
// Rows 34..37 are the live-stream (issue #16) rows; feedback follows them.
inline constexpr int k_feedback_setting_row = 38;
void ui_feedback_open();
void ui_feedback_show_failure(const std::string& game, const std::string& result,
                              const std::string& launch_id);
bool ui_feedback_visible();
bool ui_feedback_typing();
void ui_feedback_append(uint32_t codepoint);
void ui_feedback_erase();
void ui_feedback_move(int horizontal, int vertical);
void ui_feedback_activate();
void ui_feedback_review();
void ui_feedback_back();
void ui_feedback_poll();
void ui_update_modal_show(const release_info& info);
void ui_update_modal_hide();
bool ui_update_modal_visible();
void ui_update_modal_select(int index);
int ui_update_modal_selected();

enum class ui_click_type {
  none,
  tab,
  open_home,
  play,
  select_game,
  cycle_exe,
  cycle_input,
  delete_game,
  open_transfer,
  select_setting,
  select_settings_section,
  reset_settings,
  select_steam,
  steam_action,
  steam_qr,
  steam_sign_out,
  steam_refresh,
  run_tool,
  quick_menu_item,
  game_details,
  dashboard_guide,
  library_sources, library_manage, library_find,
  setting_less, setting_more, set_slider, choose_theme,
  library_filter,
  install_usb_game,
  pick_usb_folder,
  rescan_usb,
  select_usb_item,
  install_usb_item,
  cycle_mods,
  telemetry_opt_in,
  telemetry_opt_out,
  update_later,
  update_download,
  launch_retry,
  launch_view_log,
  launch_dismiss,
  crash_log_close
};
struct ui_click {
  ui_click_type type;
  int index;
  int value = 0;
};
ui_click ui_hit_test(int x, int y);
ui_click ui_steam_activate();
void ui_render();
void ui_motion_click(int x,int y);
void ui_motion_confirm(int x,int y);

} // namespace longan

#endif
