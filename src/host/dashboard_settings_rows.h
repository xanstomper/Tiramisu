#pragma once

#include "settings.h"
#include "ui.h"

#include <algorithm>
#include <cwchar>
#include <span>

namespace longan {

enum dashboard_row {
  dashboard_row_input, dashboard_row_mouse, dashboard_row_wheel, dashboard_row_vibration,
  dashboard_row_os, dashboard_row_win11, dashboard_row_write_watch, dashboard_row_steam,
  dashboard_row_qr, dashboard_row_fps, dashboard_row_sysinfo, dashboard_row_quick_menu,
  dashboard_row_vsync, dashboard_row_frame_cap, dashboard_row_heap, dashboard_row_deadzone,
  dashboard_row_audio, dashboard_row_shader, dashboard_row_resolution, dashboard_row_texture,
  dashboard_row_fsb, dashboard_row_privacy, dashboard_row_theme, dashboard_row_quick_key,
  dashboard_row_exit_key, dashboard_row_logs, dashboard_row_deferred_memory, dashboard_row_mods,
  dashboard_row_count
};

struct dashboard_choice {
  int value;
  const wchar_t* label;
};

inline constexpr dashboard_choice input_modes[] = {
    {0, L"Auto"}, {1, L"Controller"}, {2, L"Keyboard & mouse"}, {3, L"Pad to KBM"}};
inline constexpr const char* input_mode_keys[] = {"auto", "controller", "kbm", "pad2kbm"};
inline constexpr dashboard_choice frame_caps[] = {
    {0, L"Unlimited"}, {30, L"30 FPS"}, {60, L"60 FPS"}, {120, L"120 FPS"}};
inline constexpr dashboard_choice texture_qualities[] = {
    {0, L"Low"}, {1, L"Medium"}, {2, L"High"}, {3, L"Ultra"}};
inline constexpr dashboard_choice dashboard_themes[] = {
    {0, L"Champagne"}, {1, L"Midnight"}, {2, L"Evergreen"}, {3, L"Plum"}};
inline constexpr dashboard_choice quick_menu_bindings[] = {
    {0, L"Shift + Tab"}, {1, L"Ctrl + Tab"}, {2, L"F2"}, {3, L"F3"}};
inline constexpr dashboard_choice exit_game_bindings[] = {
    {0, L"Alt + F4"}, {1, L"Ctrl + F10"}};

struct dashboard_control {
  const wchar_t* label;
  const wchar_t* help;
  bool host_settings::*flag = nullptr;
  int host_settings::*number = nullptr;
  std::span<const dashboard_choice> choices = {};
  int low = 0;
  int high = 0;
  int step = 1;
};

inline constexpr dashboard_control dashboard_controls[] = {
    {L"Default input mode", L"Choose how Tiramisu exposes connected devices to games.", nullptr, nullptr, input_modes},
    {L"Controller cursor speed", L"Controls pointer movement when using a controller.",
     nullptr, &host_settings::mouse_speed, {}, 1, 100, 5},
    {L"Controller scroll speed", L"Controls the controller's wheel shortcut.",
     nullptr, &host_settings::wheel_speed, {}, 1, 100, 5},
    {L"Controller vibration", L"Passes guest vibration to a connected controller.", &host_settings::pad_vibration},
    {L"Reported Windows version", L"The version reported to guest apps. Change Windows 11 mode below."},
    {L"Windows 11 mode", L"Reports a Windows 11 build to guest apps.", &host_settings::win11_personality},
    {L"Write-watch tracking", L"Tracks modified pages for guest runtimes that request it.", &host_settings::write_watch},
    {L"Steam QR sign-in", L"Allows linking your Steam account to this console.", &host_settings::steam_auth},
    {L"Show transfer QR code", L"Shows the transfer address and QR code on the TV.", &host_settings::show_qr},
    {L"FPS counter", L"Shows the measured frame rate on screen.", &host_settings::show_fps},
    {L"System information", L"Shows runtime and console information on screen.", &host_settings::show_sysinfo},
    {L"In-game quick menu", L"Enables the configured shortcut and Steam overlay requests.", &host_settings::quick_menu_enabled},
    {L"VSync", L"Synchronizes presentation with the display refresh where supported.", &host_settings::vsync},
    {L"Frame rate cap", L"Sets the target frame rate.", nullptr, &host_settings::frame_rate_cap, frame_caps},
    {L"Guest memory budget (MB)", L"Limits guest allocations within the console's memory budget.",
     nullptr, &host_settings::memory_budget_mb, {}, 1024, 8192, 128},
    {L"Controller deadzone (%)", L"Ignores small stick movements around the neutral position.",
     nullptr, &host_settings::input_deadzone, {}, 0, 50, 5},
    {L"Audio buffer (ms)", L"Controls the requested audio latency for the next game.",
     nullptr, &host_settings::audio_buffer_ms, {}, 10, 50, 5},
    {L"Shader cache", L"Reuses compiled shaders in supported rendering paths.", &host_settings::shader_cache},
    {L"Render scale (%)", L"Changes resolution in compatible rendering paths.",
     nullptr, &host_settings::resolution_scale, {}, 50, 200, 10},
    {L"Texture quality", L"Sets the texture preference used by compatible graphics paths.", nullptr, &host_settings::texture_quality, texture_qualities},
    {L"FMOD FSB5 decoding", L"Enables the optional console decoding path.", &host_settings::fsb_decode},
    {L"Anonymous crash & launch reports", L"Choose whether Tiramisu sends crash and launch reports.",
     &host_settings::crash_report},
    {L"Dashboard theme", L"Changes the dashboard colors immediately.", nullptr, &host_settings::dashboard_theme, dashboard_themes},
    {L"Quick menu shortcut", L"Keyboard shortcut for the in-game quick menu.", nullptr, &host_settings::quick_menu_binding, quick_menu_bindings},
    {L"Exit game shortcut", L"Keyboard shortcut for exiting a running game.", nullptr, &host_settings::exit_game_binding, exit_game_bindings},
    {L"Log lines", L"Controls how many recent runtime log lines are shown.",
     nullptr, &host_settings::log_lines, {}, 4, 40, 2},
    {L"Deferred memory threshold (MB)", L"Controls when large guest allocations use deferred commit.",
     nullptr, &host_settings::deferred_vmem_threshold_mb, {}, 1, 512, 8},
    {L"Game mods", L"Enables the game mod overlays selected in your Library.", &host_settings::mods_enabled},
};
static_assert(std::size(dashboard_controls) == dashboard_row_count);

inline int dashboard_choice_index(std::span<const dashboard_choice> choices, int value) {
  for (int i = 0; i < static_cast<int>(choices.size()); ++i)
    if (choices[i].value == value) return i;
  return 0;
}

inline int dashboard_input_mode(const host_settings& settings) {
  for (int i = 0; i < static_cast<int>(std::size(input_mode_keys)); ++i)
    if (settings.default_input == input_mode_keys[i]) return i;
  return 0;
}

inline void fill_dashboard_settings_rows(const host_settings& settings, ui_setting* rows) {
  for (int i = 0; i < dashboard_row_count; ++i) {
    const auto& control = dashboard_controls[i];
    auto& row = rows[i];
    row = {};
    std::swprintf(row.label, std::size(row.label), L"%ls", control.label);
    row.is_bool = control.flag != nullptr;
    row.is_choice = !control.choices.empty();
    row.is_int = control.number && !row.is_choice;
    if (row.is_bool) {
      const bool enabled = settings.*control.flag &&
          (i != dashboard_row_privacy || settings.telemetry_prompt_done);
      row.value[0] = enabled ? L'1' : L'0';
    } else if (row.is_choice) {
      const int value = control.number ? settings.*control.number : dashboard_input_mode(settings);
      const auto& choice = control.choices[dashboard_choice_index(control.choices, value)];
      std::swprintf(row.value, std::size(row.value), L"%ls", choice.label);
    } else if (row.is_int) {
      std::swprintf(row.value, std::size(row.value), L"%d", settings.*control.number);
    } else if (i == dashboard_row_os) {
      const int build = settings.win11_personality ? std::max(22000, settings.os_build) : settings.os_build;
      std::swprintf(row.value, std::size(row.value), L"%d.%d.%d", settings.os_major, settings.os_minor, build);
    }
  }
}

inline bool edit_dashboard_settings_row(host_settings& settings, int row, int direction) {
  if (row < 0 || row >= dashboard_row_count || row == dashboard_row_privacy) return false;
  const auto& control = dashboard_controls[row];
  if (control.flag) {
    settings.*control.flag = !(settings.*control.flag);
  } else if (!control.choices.empty()) {
    const int count = static_cast<int>(control.choices.size());
    const int value = control.number ? settings.*control.number : dashboard_input_mode(settings);
    const int next = (dashboard_choice_index(control.choices, value) + (direction < 0 ? -1 : 1) + count) % count;
    if (control.number) settings.*control.number = control.choices[next].value;
    else settings.default_input = input_mode_keys[next];
  } else if (control.number) {
    auto& value = settings.*control.number;
    const int next = std::clamp(value + direction * control.step, control.low, control.high);
    if (value == next) return false;
    value = next;
  } else {
    return false;
  }
  return true;
}

template <typename KeyDown>
bool quick_menu_shortcut_down(int binding, KeyDown down) {
  switch (binding) {
    case 1: return down(0x11) && down(0x09); // Ctrl + Tab
    case 2: return down(0x71);              // F2
    case 3: return down(0x72);              // F3
    default: return down(0x10) && down(0x09); // Shift + Tab
  }
}

template <typename KeyDown>
bool exit_game_shortcut_down(int binding, KeyDown down) {
  return binding == 1 ? down(0x11) && down(0x79)  // Ctrl + F10
                      : down(0x12) && down(0x73); // Alt + F4
}

}  // namespace longan
