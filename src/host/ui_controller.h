// tiramisu/src/host/ui_controller.h
// Pure, WinRT-free controller navigation state machines shared by main.cpp,
// ui.cpp, and offline regression tests (tests/test_ui_controller.cpp).
#pragma once
#include "dashboard_tools.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <initializer_list>
#include <vector>
#include <string>

namespace longan {

// Home and Library share four fixed columns. Neither axis wraps at an edge.
constexpr int game_columns = 4;
constexpr int game_neighbor(int index, int count, int dx, int dy) {
  if (count <= 0) return 0;
  index = std::clamp(index, 0, count - 1);
  const int row = index / game_columns;
  if (dy) {
    const int next_row = row + dy;
    if (next_row < 0 || next_row > (count - 1) / game_columns) return index;
    return std::min(count - 1, next_row * game_columns + index % game_columns);
  }
  return std::clamp(index + dx, row * game_columns,
                    std::min(count, (row + 1) * game_columns) - 1);
}

// Home is a bounded view into the full collection. Every action uses the
// original library index, even when the visible cards are in a different order.
constexpr int home_capacity = 2 * game_columns;
struct home_lineup {
  std::array<int, home_capacity> games{};
  int count = 0;
  int recent_count = 0;

  int slot(int game) const {
    for (int i = 0; i < count; ++i)
      if (games[i] == game) return i;
    return -1;
  }
  int row(int game) const { return slot(game) >= game_columns ? 1 : 0; }
  int move(int game, int dx, int dy) const {
    if (!count) return 0;
    return games[game_neighbor(slot(game), count, dx, dy)];
  }
  template<class Entries>
  void rebuild(const Entries& library, const std::vector<std::string>& history) {
    count = 0;
    for (const auto& name : history) {
      if (count == home_capacity) break;
      for (int i = 0; i < int(library.size()); ++i) {
        if (library[i].name != name) continue;
        if (slot(i) < 0) games[count++] = i;
        break;
      }
    }
    recent_count = count;
    for (int i = 0; count < home_capacity && i < int(library.size()); ++i)
      if (slot(i) < 0) games[count++] = i;
  }
};

inline void remember_game(std::vector<std::string>& history, const std::string& name) {
  if (name.empty() || name.find_first_of("\r\n") != std::string::npos) return;
  history.erase(std::remove(history.begin(), history.end(), name), history.end());
  history.insert(history.begin(), name);
  if (history.size() > home_capacity) history.resize(home_capacity);
}

// Row units keep a running transition stable across resolution changes.
// Retarget from the displayed position when a stick or wheel repeats.
struct row_scroll {
  float position = 0, start = 0, progress = 1;
  int target = 0;
  void snap(int row) {
    target = row;
    position = start = float(row);
    progress = 1;
  }
  void advance(int row, float seconds, bool instant) {
    if (instant) { snap(row); return; }
    if (row != target) {
      target = row;
      start = position;
      progress = 0;
    }
    if (progress >= 1) return;
    progress = std::clamp(progress + seconds / .24f, 0.f, 1.f);
    const float t = 1 - progress;
    position = float(target) + (start - float(target)) * t * t * t;
  }
};

// Aspect-preserving foreground, with a separate full-bleed backing when needed.
struct cover_fit { float x, y, w, h; };
constexpr cover_fit fit_cover(float w, float h, float image_w, float image_h) {
  if (image_w <= 0 || image_h <= 0) return {0, 0, w, h};
  const float scale = std::min(w / image_w, h / image_h);
  const float fw = image_w * scale, fh = image_h * scale;
  return {(w - fw) * .5f, (h - fh) * .5f, fw, fh};
}

// Steam's 616x353 "main capsule" was the preferred library-card download
// before the shelf switched to the 460x215 header. A cache file of exactly
// that size left in the covers directory is such a legacy download: on the
// wide shelf tile it is pillarboxed, and the old fit path drew darkened
// copies of the art in the side bars. Header art (460x215) fills the tile.
constexpr bool cover_art_is_legacy_capsule_card(unsigned w, unsigned h) {
  return w == 616 && h == 353;
}

// A vertical mod list never inherits root-grid navigation.
inline int tool_neighbor(int index, int count, bool grid, int dx, int dy) {
  const int cols = grid ? tool_columns : 1;
  const int next = index + (dy ? cols * dy : dx);
  if (!dy && index/cols != next/cols) return index;
  return next >= 0 && next < count ? next : index;
}

// ============================================================================
// 1. Responsive Console-Standard D-Pad & Left-Stick Navigation Repeater
// ============================================================================
// - Immediate 0-frame edge response on initial press
// - Smooth console-standard hold-to-repeat (360 ms initial, 100 ms steady)
// - Clean reset on direction change
// - Strict D-pad / keyboard priority over left stick (stick drift never
//   fights or cancels D-pad input)
// - Left-stick deadzone + hysteresis + dominant-axis cardinal lock (no
//   threshold chatter, no diagonal double-firing)
enum class nav_dir : int {
  none = 0,
  up = 1,
  down = 2,
  left = 3,
  right = 4,
};

struct nav_pulse_result {
  bool up = false;
  bool down = false;
  bool left = false;
  bool right = false;

  constexpr bool any() const { return up || down || left || right; }
  constexpr int dx() const { return (right ? 1 : 0) - (left ? 1 : 0); }
  constexpr int dy() const { return (down ? 1 : 0) - (up ? 1 : 0); }
};

class gamepad_nav_repeater {
 public:
  static constexpr uint64_t k_initial_delay_ms = 360ull;
  static constexpr uint64_t k_repeat_interval_ms = 100ull;
  static constexpr int k_min_stick_engage = 14000;   // ~43% stick deflection
  static constexpr int k_max_stick_engage = 26000;   // ~79% cap

  void reset() {
    stick_dir_ = nav_dir::none;
    held_dir_ = nav_dir::none;
    next_repeat_ms_ = 0;
  }

  nav_pulse_result poll(uint64_t now_ms,
                        bool dpad_up, bool dpad_down, bool dpad_left, bool dpad_right,
                        int16_t stick_lx, int16_t stick_ly, int deadzone_pct,
                        bool kb_up = false, bool kb_down = false,
                        bool kb_left = false, bool kb_right = false) {
    // 1. Digital directions (D-pad + keyboard) with opposite cancellation.
    const bool dig_up = (dpad_up || kb_up) && !(dpad_down || kb_down);
    const bool dig_dn = (dpad_down || kb_down) && !(dpad_up || kb_up);
    const bool dig_lt = (dpad_left || kb_left) && !(dpad_right || kb_right);
    const bool dig_rt = (dpad_right || kb_right) && !(dpad_left || kb_left);

    nav_dir dir = nav_dir::none;
    if (dig_up || dig_dn || dig_lt || dig_rt) {
      // Digital input has strict priority over analog stick.
      // If a digital diagonal is pressed, preserve the currently held axis
      // or prefer vertical for list navigation.
      if (held_dir_ == nav_dir::up && dig_up) dir = nav_dir::up;
      else if (held_dir_ == nav_dir::down && dig_dn) dir = nav_dir::down;
      else if (held_dir_ == nav_dir::left && dig_lt) dir = nav_dir::left;
      else if (held_dir_ == nav_dir::right && dig_rt) dir = nav_dir::right;
      else if (dig_up) dir = nav_dir::up;
      else if (dig_dn) dir = nav_dir::down;
      else if (dig_lt) dir = nav_dir::left;
      else if (dig_rt) dir = nav_dir::right;
      // Clear analog hysteresis latch while digital drives navigation.
      stick_dir_ = nav_dir::none;
    } else {
      dir = eval_left_stick(stick_lx, stick_ly, deadzone_pct);
    }

    nav_pulse_result out{};
    if (dir == nav_dir::none) {
      held_dir_ = nav_dir::none;
      next_repeat_ms_ = 0;
      return out;
    }

    bool fire = false;
    if (dir != held_dir_) {
      // Edge-triggered immediate response on press or direction change.
      held_dir_ = dir;
      next_repeat_ms_ = now_ms + k_initial_delay_ms;
      fire = true;
    } else if (now_ms >= next_repeat_ms_) {
      next_repeat_ms_ = now_ms + k_repeat_interval_ms;
      fire = true;
    }

    if (fire) {
      out.up = (dir == nav_dir::up);
      out.down = (dir == nav_dir::down);
      out.left = (dir == nav_dir::left);
      out.right = (dir == nav_dir::right);
    }
    return out;
  }

  nav_dir held_direction() const { return held_dir_; }

 private:
  nav_dir eval_left_stick(int16_t lx, int16_t ly, int deadzone_pct) {
    const int dz = std::clamp(deadzone_pct, 0, 50);
    const int dz_raw = (32767 * dz) / 100;
    const int engage = std::clamp(std::max(k_min_stick_engage, dz_raw + 3500),
                                  k_min_stick_engage, k_max_stick_engage);
    const int release = (engage * 65) / 100;  // 35% hysteresis band

    const int ax = std::abs(static_cast<int>(lx));
    const int ay = std::abs(static_cast<int>(ly));

    // Check if current latched stick direction is still above release threshold.
    if (stick_dir_ != nav_dir::none) {
      const bool keep_up = (stick_dir_ == nav_dir::up && ly >= release && ay * 100 >= ax * 85);
      const bool keep_dn = (stick_dir_ == nav_dir::down && ly <= -release && ay * 100 >= ax * 85);
      const bool keep_lt = (stick_dir_ == nav_dir::left && lx <= -release && ax * 100 >= ay * 85);
      const bool keep_rt = (stick_dir_ == nav_dir::right && lx >= release && ax * 100 >= ay * 85);
      if (keep_up || keep_dn || keep_lt || keep_rt) {
        return stick_dir_;
      }
      stick_dir_ = nav_dir::none;
    }

    // Engage only when dominant axis clearly passes the engage threshold.
    if (ax < engage && ay < engage) return nav_dir::none;
    if (ay >= ax) {
      stick_dir_ = (ly > 0) ? nav_dir::up : nav_dir::down;
    } else {
      stick_dir_ = (lx > 0) ? nav_dir::right : nav_dir::left;
    }
    return stick_dir_;
  }

  nav_dir stick_dir_ = nav_dir::none;
  nav_dir held_dir_ = nav_dir::none;
  uint64_t next_repeat_ms_ = 0;
};

// ============================================================================
// 2. Launch Failed Modal Controller Focus State Machine
// ============================================================================
// Shared by the full-screen failed launch loader AND the persistent failed-
// launch card on Home & Library.
// - Defaults focus to Dismiss (Close) so both A and B exit safely with zero
//   accidental re-launch loops.
// - D-pad Left/Right moves cleanly across Dismiss | Retry | View log.
// - Traps directional input while open and remembers the focused game index.
enum class launch_failure_btn : int {
  dismiss = 0,
  retry = 1,
  view_log = 2,
  count = 3,
};

enum class launch_failure_action : int {
  none = 0,
  dismiss = 1,
  retry = 2,
  view_log = 3,
};

class launch_failure_modal_nav {
 public:
  void open(int restore_game_index = -1) {
    open_ = true;
    focused_ = launch_failure_btn::dismiss;
    if (restore_game_index >= 0) restore_game_index_ = restore_game_index;
  }

  void close() {
    open_ = false;
    focused_ = launch_failure_btn::dismiss;
  }

  bool is_open() const { return open_; }
  launch_failure_btn focused() const { return focused_; }
  int focused_index() const { return static_cast<int>(focused_); }
  int restore_game_index() const { return restore_game_index_; }

  bool move(int delta) {
    if (!open_ || delta == 0) return false;
    const int cur = static_cast<int>(focused_);
    const int next = std::clamp(cur + delta, 0, static_cast<int>(launch_failure_btn::count) - 1);
    if (next == cur) return false;
    focused_ = static_cast<launch_failure_btn>(next);
    return true;
  }

  void focus_button(launch_failure_btn btn) {
    const int idx = std::clamp(static_cast<int>(btn), 0,
                               static_cast<int>(launch_failure_btn::count) - 1);
    focused_ = static_cast<launch_failure_btn>(idx);
  }

  launch_failure_action activate() {
    if (!open_) return launch_failure_action::none;
    switch (focused_) {
      case launch_failure_btn::dismiss:
        open_ = false;
        return launch_failure_action::dismiss;
      case launch_failure_btn::retry:
        return launch_failure_action::retry;
      case launch_failure_btn::view_log:
        return launch_failure_action::view_log;
      default:
        return launch_failure_action::none;
    }
  }

  launch_failure_action back() {
    if (!open_) return launch_failure_action::none;
    open_ = false;
    focused_ = launch_failure_btn::dismiss;
    return launch_failure_action::dismiss;
  }

  launch_failure_action shortcut_view_log() const {
    return open_ ? launch_failure_action::view_log : launch_failure_action::none;
  }

 private:
  bool open_ = false;
  launch_failure_btn focused_ = launch_failure_btn::dismiss;
  int restore_game_index_ = 0;
};

// ============================================================================
// 3. Two-Zone Controller-First Settings Navigation & Scroll Model
// ============================================================================
// Pointer previews are transient. Never write them into the launch selection.
struct title_preview {
  int candidate = -1;
  float dwell = 0;
  int update(int selected, int hover, float dt) {
    if (hover < 0 || hover == selected) {
      *this = {};
      return selected;
    }
    if (candidate != hover) {
      candidate = hover;
      dwell = 0;
    } else {
      dwell = std::min(.12f, dwell + std::clamp(dt, 0.f, .05f));
    }
    return dwell >= .12f ? candidate : selected;
  }
};

// Single source of truth for all settings rows across 7 sections,
// including row 28 ("Play startup animation") in Appearance.
// - Zone 0 (sidebar): 7 categories + Reset Defaults (index 7)
// - Zone 1 (rows): scrollable row list with automatic viewport tracking
inline constexpr int k_title_background_row = 39;
// Controller remap rows, appended after dashboard rows so ids never renumber.
// Button map and invert-X are profile/web-only (no TV text editor).
inline constexpr int k_pad_swap_sticks_row = 57;
inline constexpr int k_pad_invert_ly_row = 58;
inline constexpr int k_pad_invert_ry_row = 59;
inline constexpr int k_pad_swap_triggers_row = 60;
inline constexpr int k_pad_trigger_threshold_row = 61;
inline constexpr int k_pad_deadzone_row = 62;
inline constexpr int k_pad_sensitivity_row = 63;
inline constexpr int k_settings_total_rows = k_pad_sensitivity_row + 1;

// Controller steps and the pointer's slider share limits. The first two
// speed settings also allow a final partial step to either endpoint.
struct setting_range {
  int low, high, step;
  constexpr int value_at(float fraction) const {
    if (fraction<=0) return low;
    if (fraction>=1) return high;
    const float target = low + fraction*(high-low);
    return std::clamp(int(target/step+.5f)*step,low,high);
  }
};
constexpr setting_range slider_range(int row) {
  switch (row) {
    case 1: return {1,100,2};
    case 2: return {1,100,5};
    case 14: return {1024,8192,128};
    case 15: return {0,50,5};
    case 16: return {10,50,5};
    case 18: return {50,200,10};
    case 24: return {50,100,5};
    case 32: return {0,100,5};
    case 36: return {1,50,1};
    case 44: return {0,65,5};
    case 49: return {4,40,1};
    case 50: return {1,512,1};
    case 54: return {0,100,5};
    case 55: return {5,120,5};
    case 61: return {0,250,5};
    case 62: return {0,50,5};
    case 63: return {10,200,10};
    default: return {0,0,1};
  }
}
inline constexpr int k_settings_section_count = 7;
inline constexpr int k_settings_reset_sidebar_idx = k_settings_section_count;  // 7
inline constexpr int k_settings_sidebar_item_count = k_settings_section_count + 1;  // 8

struct settings_section_def {
  const wchar_t* title;
  const wchar_t* description;
  int row_count;
  std::array<int, 16> rows;
};

inline constexpr std::array<settings_section_def, k_settings_section_count>
    k_settings_section_defs = {{
        {L"Input",
         L"Set how the sticks move the pointer and when the controller vibrates.",
         13,
         {0, 1, 2, 3, 43, 15, k_pad_swap_sticks_row, k_pad_invert_ly_row,
          k_pad_invert_ry_row, k_pad_swap_triggers_row,
          k_pad_trigger_threshold_row, k_pad_deadzone_row,
          k_pad_sensitivity_row}},
        {L"Display",
         L"Adjust frame rate and image quality. Scroll down for streaming and performance overlays.",
         15,
         {12, 13, 18, 19, 29, 30, 31, 32, 33, 34, 35, 36, 37, 9, 10}},
        {L"Appearance",
         L"Choose a theme and see how game artwork will look on Home.",
         13,
         {22, 23, 25, 24, k_title_background_row, 40, 41, 44, 26, 42, 55, 28, 46}},
        {L"Audio",
         L"Choose menu sounds and adjust the delay between game action and audio.",
         4,
         {45, 54, 16, 20}},
        {L"Console",
         L"Steam linking, LAN dashboard, updates and in-game menu.",
         7,
         {56, 7, 8, 11, 27, 47, 48}},
        {L"Compatibility",
         L"Change the Windows version games see, adjust memory limits and reuse compiled shaders.",
         9,
         {4, 5, 6, 14, 17, 50, 51, 52, 53}},
        {L"Help & Feedback",
         L"Send feedback or manage anonymous crash and launch reports.",
         3,
         {38, 21, 49}},
    }};

enum class settings_focus_zone : int {
  sidebar = 0,
  rows = 1,
};

enum class settings_nav_action : int {
  none = 0,
  moved = 1,
  adjust_left = 2,
  adjust_right = 3,
  activate_row = 4,
  reset_defaults = 5,
  exit_to_home = 6,
};

// The D-pad crosses page boundaries naturally. X and pointer shortcuts
// land on the first setting without activating it.
inline constexpr int appearance_section = 2;
struct appearance_page {
  const wchar_t* title;
  int first, end;
};
inline constexpr std::array<appearance_page,3> appearance_pages{{
    {L"Theme",0,4}, {L"Game art",4,8}, {L"Motion",8,13}
}};
static_assert(appearance_pages.back().end==k_settings_section_defs[appearance_section].row_count);
constexpr int appearance_page_at(int slot) {
  for (int i=0;i<int(appearance_pages.size());++i)
    if (slot<appearance_pages[i].end) return i;
  return 0;
}

class settings_nav_state {
 public:
  settings_focus_zone zone() const { return zone_; }
  bool in_sidebar() const { return zone_ == settings_focus_zone::sidebar; }
  int sidebar_index() const { return sidebar_idx_; }
  bool on_reset_button() const {
    return zone_ == settings_focus_zone::sidebar &&
           sidebar_idx_ == k_settings_reset_sidebar_idx;
  }
  int active_section() const { return active_section_; }
  int row_slot() const { return row_slot_; }
  int scroll_offset() const { return scroll_offset_; }
  int visible_rows() const { return visible_rows_; }

  int selected_row_id() const {
    const auto& sec = k_settings_section_defs[active_section_];
    const int slot = std::clamp(row_slot_, 0, sec.row_count - 1);
    return sec.rows[slot];
  }

  void open_appearance_page(int page) {
    if (page<0 || page>=int(appearance_pages.size())) return;
    select_section(appearance_section,true);
    row_slot_=appearance_pages[page].first;
    clamp_scroll();
  }

  void set_visible_rows(int vis) {
    visible_rows_ = std::max(1, vis);
    clamp_scroll();
  }

  void select_section(int sec_idx, bool focus_rows = false) {
    active_section_ = std::clamp(sec_idx, 0, k_settings_section_count - 1);
    sidebar_idx_ = active_section_;
    row_slot_ = 0;
    scroll_offset_ = 0;
    zone_ = focus_rows ? settings_focus_zone::rows : settings_focus_zone::sidebar;
    clamp_scroll();
  }

  void sync_to_row_id(int row_id, bool focus_rows = true) {
    for (int s = 0; s < k_settings_section_count; ++s) {
      const auto& sec = k_settings_section_defs[s];
      for (int r = 0; r < sec.row_count; ++r) {
        if (sec.rows[r] == row_id) {
          active_section_ = s;
          sidebar_idx_ = s;
          row_slot_ = r;
          if (focus_rows) zone_ = settings_focus_zone::rows;
          clamp_scroll();
          return;
        }
      }
    }
  }

  void set_zone(settings_focus_zone z) {
    zone_ = z;
    if (z == settings_focus_zone::rows && sidebar_idx_ >= k_settings_section_count) {
      sidebar_idx_ = active_section_;
    }
    clamp_scroll();
  }

  settings_nav_action step_vertical(int dir) {
    if (dir == 0) return settings_nav_action::none;
    if (in_sidebar()) return move_tile(0,dir);
    const auto& sec = k_settings_section_defs[active_section_];
    const int next = std::clamp(row_slot_ + dir, 0, sec.row_count - 1);
    if (next == row_slot_) return settings_nav_action::none;
    row_slot_ = next;
    clamp_scroll();
    return settings_nav_action::moved;
  }

  settings_nav_action step_horizontal(int dir, bool current_row_adjustable) {
    if (dir == 0) return settings_nav_action::none;
    if (in_sidebar()) return move_tile(dir,0);
    // In rows zone:
    if (current_row_adjustable) {
      return (dir < 0) ? settings_nav_action::adjust_left : settings_nav_action::adjust_right;
    }
    if (dir < 0) {
      zone_ = settings_focus_zone::sidebar;
      sidebar_idx_ = active_section_;
      return settings_nav_action::moved;
    }
    return settings_nav_action::none;
  }

  settings_nav_action activate() {
    if (zone_ == settings_focus_zone::sidebar) {
      if (sidebar_idx_ == k_settings_reset_sidebar_idx) {
        return settings_nav_action::reset_defaults;
      }
      active_section_ = sidebar_idx_;
      zone_ = settings_focus_zone::rows;
      clamp_scroll();
      return settings_nav_action::moved;
    }
    return settings_nav_action::activate_row;
  }

  settings_nav_action back() {
    if (zone_ == settings_focus_zone::rows) {
      zone_ = settings_focus_zone::sidebar;
      sidebar_idx_ = active_section_;
      return settings_nav_action::moved;
    }
    return settings_nav_action::exit_to_home;
  }

  settings_nav_action cycle_section(int delta) {
    const int next = (active_section_ + delta + k_settings_section_count) %
                     k_settings_section_count;
    active_section_ = next;
    sidebar_idx_ = next;
    row_slot_ = 0;
    scroll_offset_ = 0;
    clamp_scroll();
    return settings_nav_action::moved;
  }

 private:
  // The old sidebar zone is now a four-column console category grid.
  settings_nav_action move_tile(int dx,int dy) {
    const int next=game_neighbor(sidebar_idx_,k_settings_sidebar_item_count,dx,dy);
    if (next==sidebar_idx_) return settings_nav_action::none;
    if (next==k_settings_reset_sidebar_idx) sidebar_idx_=next;
    else select_section(next);
    return settings_nav_action::moved;
  }

  void clamp_scroll() {
    const int count = k_settings_section_defs[active_section_].row_count;
    row_slot_ = std::clamp(row_slot_, 0, std::max(0, count - 1));
    const int max_scroll = std::max(0, count - visible_rows_);
    if (row_slot_ < scroll_offset_) scroll_offset_ = row_slot_;
    if (row_slot_ >= scroll_offset_ + visible_rows_)
      scroll_offset_ = row_slot_ - visible_rows_ + 1;
    scroll_offset_ = std::clamp(scroll_offset_, 0, max_scroll);
  }

  settings_focus_zone zone_ = settings_focus_zone::rows;
  int sidebar_idx_ = 0;
  int active_section_ = 0;
  int row_slot_ = 0;
  int scroll_offset_ = 0;
  int visible_rows_ = 7;
};

}  // namespace longan
